// Port of OrcaSlicer #17073 (tests/fff_print/test_multifilament.cpp): a model painted all over with one filament
// prints only that filament, so spiral vase mode accepts it.
//
// Edge has no shared multifilament_config() / tools_for_role() helpers, so they are written here. Edge replaced
// mmu_segmented_region_max_width with paint_depth_mode (the old key is only migrated on load), so upstream's band
// cases are a bounded paint depth here, and a bounded paint depth is refused with beam interlocking too.

#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include "test_data.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <initializer_list>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace Slic3r;

namespace {

// One nozzle and `filaments` filaments, as upstream's test helper of the same name.
DynamicPrintConfig multifilament_config(unsigned int filaments, std::initializer_list<ConfigBase::SetDeserializeItem> extra)
{
    static const char *palette[] = { "#FF0000", "#00FF00", "#0000FF", "#FFFF00" };
    std::string diameters, colours, flush;
    for (unsigned int i = 0; i < filaments; ++ i) {
        diameters += (i ? "," : "") + std::string("1.75");
        colours   += (i ? ";" : "") + std::string(palette[i % 4]);
        for (unsigned int j = 0; j < filaments; ++ j)
            flush += ((i || j) ? "," : "") + std::string(i == j ? "0" : "280");
    }
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "nozzle_diameter", "0.4" }, { "filament_diameter", diameters } });
    config.set_num_filaments(filaments);
    const auto &defaults = FullPrintConfig::defaults();
    for (const char *key : { "filament_type", "filament_vendor", "filament_start_gcode", "nozzle_temperature", "nozzle_temperature_initial_layer" })
        static_cast<ConfigOptionVectorBase *>(config.option(key, true))->resize(filaments, defaults.option(key));
    config.set_deserialize_strict({ { "filament_colour", colours }, { "flush_volumes_matrix", flush }, { "single_extruder_multi_material", "1" } });
    config.set_deserialize_strict(extra);
    return config;
}

// A bounded paint depth: "" keeps the default (unlimited), "walls" and "millimeters" limit the paint to a band.
void set_paint_depth(DynamicPrintConfig &config, const std::string &mode)
{
    if (mode.empty())
        return;
    config.set_deserialize_strict({ { "paint_depth_mode", mode } });
    if (mode == "millimeters")
        config.set_deserialize_strict({ { "paint_depth_mm", "1" } });
}

// Paints the first `facets` facets of `volume` with `state` and the rest, if `rest` is not NONE, with `rest`.
void paint(ModelVolume &volume, int facets, EnforcerBlockerType state, EnforcerBlockerType rest = EnforcerBlockerType::NONE)
{
    TriangleSelector selector(volume.mesh());
    const int        all = int(volume.mesh().its.indices.size());
    for (int facet = 0; facet < all; ++ facet) {
        if (facet < facets)
            selector.set_facet(facet, state);
        else if (rest != EnforcerBlockerType::NONE)
            selector.set_facet(facet, rest);
    }
    REQUIRE(volume.mmu_segmentation_facets.set(selector));
}

int facet_count(const ModelVolume &volume) { return int(volume.mesh().its.indices.size()); }

// 0-based tools of the object's extrusions (start G-code, skirt, brim and tower left out), and of its walls only.
struct ObjectTools
{
    std::set<int> all;
    std::set<int> walls;
    // Every T command of the whole G-code, start G-code included.
    std::set<int> tool_changes;
};

ObjectTools object_tools(const std::string &gcode, const DynamicPrintConfig &config)
{
    ObjectTools out;
    std::string type;
    int         tool = -1;
    GCodeReader reader;
    reader.apply_config(config);
    reader.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        std::string raw(line.raw());
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\r'))
            raw.pop_back();
        const std::string_view cmd = line.cmd();
        if (raw.rfind(";TYPE:", 0) == 0)
            type = raw.substr(6);
        else if (raw.rfind("; FEATURE: ", 0) == 0)
            type = raw.substr(11);
        else if (cmd.size() > 1 && cmd[0] == 'T' && std::isdigit(static_cast<unsigned char>(cmd[1]))) {
            tool = std::atoi(cmd.data() + 1);
            if (tool < 64) // not the T255 / T1000 style machine commands
                out.tool_changes.insert(tool);
        }
        else if (line.extruding(self) && line.dist_XY(self) > 0) {
            std::string lower = type;
            for (char &c : lower)
                c = char(std::tolower(static_cast<unsigned char>(c)));
            if (lower.empty() || lower.find("custom") != std::string::npos || lower.find("tower") != std::string::npos ||
                lower.find("skirt") != std::string::npos || lower.find("brim") != std::string::npos)
                return;
            out.all.insert(tool);
            if (lower.find("wall") != std::string::npos || lower.find("perimeter") != std::string::npos)
                out.walls.insert(tool);
        }
    });
    return out;
}

bool refused_for_materials(const std::string &error) { return error.find("more than one material") != std::string::npos; }

bool has_shrinkage_mismatch_warning(const std::vector<StringObjectException> &warnings)
{
    return std::any_of(warnings.begin(), warnings.end(), [](const StringObjectException &w) {
        return w.string.find("Filament shrinkage will not be used") != std::string::npos;
    });
}

// X size of the middle layer of the (processed) first object.
double middle_layer_width(const Print &print)
{
    const PrintObject &object  = *print.objects().front();
    const BoundingBox  extents = get_extents(object.get_layer(int(object.layer_count() / 2))->lslices);
    return unscale<double>(extents.size().x());
}

} // namespace

TEST_CASE("Spiral vase mode prints a model painted all over with a filament other than its own", "[MultiFilament][PaintedVase]")
{
    // Painting the whole cube leaves only filament 2. Painting half of it, or limiting the paint to a band near the
    // walls, leaves two filaments, which spiral vase can't print. Upstream lets beam interlocking turn the band off;
    // in Edge a bounded paint depth also keeps the sparse infill on the object's filament, so the band is refused
    // with the beam too.
    const bool        all_over   = GENERATE(true, false);
    const std::string paint_mode = GENERATE(as<std::string>{}, "", "walls", "millimeters");
    const bool        beam       = GENERATE(false, true);
    CAPTURE(all_over, paint_mode, beam);
    auto config = multifilament_config(2, {
        { "spiral_mode",        1 },
        { "enable_prime_tower", 0 },
        { "skirt_loops",        0 },
        { "brim_type",          "no_brim" },
        { "gcode_comments",     1 },
        { "layer_change_gcode", "G92 E0" },
        { "interlocking_beam",  beam },
    });
    set_paint_depth(config, paint_mode);
    Print print;
    Model model;
    Test::init_print({ TriangleMesh(make_cube(20., 20., 20.)) }, print, model, config);
    ModelVolume *volume = model.objects.front()->volumes.front();
    paint(*volume, all_over ? facet_count(*volume) : facet_count(*volume) / 2, EnforcerBlockerType::Extruder2);
    CHECK(volume->is_mm_painted_everywhere() == all_over);
    print.apply(model, config);

    const std::string error = print.validate().string;
    if (!all_over || !paint_mode.empty()) {
        CHECK(refused_for_materials(error));
        return;
    }
    INFO(error);
    REQUIRE(error.empty());
    const ObjectTools tools = object_tools(Test::gcode(print), config);
    CHECK(tools.walls == std::set<int>{ 1 });
    CHECK(tools.all == std::set<int>{ 1 });
}

// Port of OrcaSlicer #18065 (tests/fff_print/test_multifilament.cpp). Upstream's band key
// mmu_segmented_region_max_width is a bounded paint depth in Edge.
TEST_CASE("Filament shrinkage applies to a model painted all over with a filament other than its own", "[MultiFilament][PaintedVase]")
{
    const bool        all_over   = GENERATE(true, false);
    const std::string paint_mode = GENERATE(as<std::string>{}, "", "walls");
    CAPTURE(all_over, paint_mode);
    auto config = multifilament_config(2, {
        { "filament_shrink",         "100%,90%" },
        { "enable_prime_tower",      0 },
        { "xy_contour_compensation", 0. },
        { "layer_change_gcode",      "G92 E0" },
    });
    set_paint_depth(config, paint_mode);
    Print print;
    Model model;
    Test::init_print({ TriangleMesh(make_cube(20., 20., 20.)) }, print, model, config);
    ModelVolume *volume = model.objects.front()->volumes.front();
    paint(*volume, all_over ? facet_count(*volume) : facet_count(*volume) / 2, EnforcerBlockerType::Extruder2);
    print.apply(model, config);

    std::vector<StringObjectException> warnings;
    REQUIRE(print.validate(&warnings).string.empty());
    const bool applied = all_over && paint_mode.empty();
    CHECK(has_shrinkage_mismatch_warning(warnings) == !applied);
    print.set_status_silent();
    print.process();
    CHECK_THAT(middle_layer_width(print), Catch::Matchers::WithinAbs(applied ? 20. * 100. / 90. : 20., 0.01));
}

// ---------------------------------------------------------------------------------------------------------------
// Edge regression tests: what the painted-all-over shortcut changes, and what it leaves as it was.

namespace {

// MixedFilamentManager's auto-generated pairs are a process-wide switch: off for a test, restored after it.
struct PaintedVaseAutoGenerateOff
{
    bool saved { MixedFilamentManager::auto_generate_enabled() };
    PaintedVaseAutoGenerateOff() { MixedFilamentManager::set_auto_generate_enabled(false); }
    ~PaintedVaseAutoGenerateOff() { MixedFilamentManager::set_auto_generate_enabled(saved); }
};

enum class Paint { None, Half, AllOverFilament2, AllOverFilaments2And3, AllOverMixedSlot };

const char *paint_name(Paint paint)
{
    switch (paint) {
    case Paint::None:                  return "unpainted";
    case Paint::Half:                  return "half painted with filament 2";
    case Paint::AllOverFilament2:      return "painted all over with filament 2";
    case Paint::AllOverFilaments2And3: return "painted all over with filaments 2 and 3";
    case Paint::AllOverMixedSlot:      return "painted all over with mixed slot 4";
    }
    return "";
}

// Three filaments on one nozzle; filament 4 is a mixed slot of filaments 2 and 3.
DynamicPrintConfig painted_vase_config(const std::string &shrink, std::initializer_list<ConfigBase::SetDeserializeItem> extra)
{
    auto config = multifilament_config(3, {
        { "filament_shrink",         shrink },
        { "enable_prime_tower",      0 },
        { "skirt_loops",             0 },
        { "brim_type",               "no_brim" },
        { "gcode_comments",          1 },
        { "layer_change_gcode",      "G92 E0" },
        { "xy_contour_compensation", 0. },
    });
    MixedFilamentManager mgr;
    mgr.add_custom_filament(2, 3, 50, { "#FF0000", "#00FF00", "#0000FF" });
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
    config.set_deserialize_strict(extra);
    return config;
}

// A 20 mm cube painted as told; init_print() assigns the part filament 1. The caller applies the model again.
ModelVolume &painted_cube(Print &print, Model &model, const DynamicPrintConfig &config, Paint paint_kind)
{
    Test::init_print({ TriangleMesh(make_cube(20., 20., 20.)) }, print, model, config);
    ModelVolume &volume = *model.objects.front()->volumes.front();
    const int    all    = facet_count(volume);
    switch (paint_kind) {
    case Paint::None:                  break;
    case Paint::Half:                  paint(volume, all / 2, EnforcerBlockerType::Extruder2); break;
    case Paint::AllOverFilament2:      paint(volume, all, EnforcerBlockerType::Extruder2); break;
    case Paint::AllOverFilaments2And3: paint(volume, all / 2, EnforcerBlockerType::Extruder2, EnforcerBlockerType::Extruder3); break;
    case Paint::AllOverMixedSlot:      paint(volume, all, EnforcerBlockerType::Extruder4); break;
    }
    CHECK(volume.is_mm_painted_everywhere() == (paint_kind != Paint::None && paint_kind != Paint::Half));
    return volume;
}

// The print's mixed slot 4 (0-based 3) is filaments 2 and 3 (0-based 1 and 2).
void require_mixed_slot_is_2_and_3(const Print &print)
{
    std::vector<unsigned int> ids { 3 };
    print.mixed_filament_manager().expand_0based_extruder_ids(ids, 3);
    REQUIRE(ids == std::vector<unsigned int>{ 1, 2 });
}

} // namespace

TEST_CASE("Spiral vase accepts a painted model only when it prints one physical filament", "[EdgePaintedVase]")
{
    const PaintedVaseAutoGenerateOff auto_generate_off;
    struct Case { Paint paint; bool accepted; int tool; };
    const Case cases[] = {
        { Paint::None,                  true,  0 },  // as before: the part's own filament
        { Paint::Half,                  false, -1 }, // as before: own filament + filament 2
        { Paint::AllOverFilament2,      true,  1 },  // new: the own filament never prints
        { Paint::AllOverFilaments2And3, false, -1 }, // as before: two painted filaments
        { Paint::AllOverMixedSlot,      false, -1 }, // the mixed slot prints filaments 2 and 3
    };
    for (const Case &c : cases) {
        DYNAMIC_SECTION(paint_name(c.paint))
        {
            const auto config = painted_vase_config("100%,100%,100%", { { "spiral_mode", 1 } });
            Print print;
            Model model;
            painted_cube(print, model, config, c.paint);
            print.apply(model, config);
            require_mixed_slot_is_2_and_3(print);
            const std::string error = print.validate().string;
            INFO(error);
            if (c.accepted) {
                REQUIRE(error.empty());
                const ObjectTools tools = object_tools(Test::gcode(print), config);
                CHECK(tools.walls == std::set<int>{ c.tool });
                CHECK(tools.all == std::set<int>{ c.tool });
                // Nor is the part's own filament loaded anywhere else, the start G-code included.
                CHECK(tools.tool_changes == std::set<int>{ c.tool });
            } else
                CHECK(refused_for_materials(error));
        }
    }
}

TEST_CASE("Spiral vase accepts a painted-all-over model with an outer wall filament", "[EdgePaintedVase]")
{
    // The paint wins over the outer wall filament (owner, 2026-12-23), so the vase prints with filament 2 only.
    const PaintedVaseAutoGenerateOff auto_generate_off;
    const bool on_part = GENERATE(true, false);
    CAPTURE(on_part);
    auto config = painted_vase_config("100%,100%,100%", { { "spiral_mode", 1 } });
    if (! on_part)
        config.set_deserialize_strict({ { "outer_wall_filament", "3" } });
    Print print;
    Model model;
    ModelVolume &volume = painted_cube(print, model, config, Paint::AllOverFilament2);
    if (on_part)
        volume.config.set("outer_wall_filament", 1);
    else
        volume.config.erase("extruder"); // an assigned filament would replace the process's outer wall filament
    print.apply(model, config);
    const std::string error = print.validate().string;
    INFO(error);
    REQUIRE(error.empty());
    const ObjectTools tools = object_tools(Test::gcode(print), config);
    CHECK(tools.walls == std::set<int>{ 1 });
    CHECK(tools.all == std::set<int>{ 1 });
}

TEST_CASE("Spiral vase still refuses a painted-all-over model with a filament the paint does not take", "[EdgePaintedVase]")
{
    // An ironing filament of the part's own is not replaced by the paint.
    const PaintedVaseAutoGenerateOff auto_generate_off;
    const auto config = painted_vase_config("100%,100%,100%", { { "spiral_mode", 1 }, { "ironing_type", "top" } });
    Print print;
    Model model;
    ModelVolume &volume = painted_cube(print, model, config, Paint::AllOverFilament2);
    volume.config.set("ironing_filament", 1);
    print.apply(model, config);
    const std::string error = print.validate().string;
    INFO(error);
    CHECK(refused_for_materials(error));
}

TEST_CASE("Spiral vase accepts a painted-all-over model with an interlocking depth but no paint depth bound", "[EdgePaintedVase]")
{
    // Edge keeps interlocking off while the paint depth is unlimited, so this is no band (upstream refuses it).
    const PaintedVaseAutoGenerateOff auto_generate_off;
    const auto config = painted_vase_config("100%,100%,100%", { { "spiral_mode", 1 }, { "mmu_segmented_region_interlocking_depth", 1. } });
    Print print;
    Model model;
    painted_cube(print, model, config, Paint::AllOverFilament2);
    print.apply(model, config);
    const std::string error = print.validate().string;
    INFO(error);
    REQUIRE(error.empty());
    const ObjectTools tools = object_tools(Test::gcode(print), config);
    CHECK(tools.all == std::set<int>{ 1 });
}

TEST_CASE("Filament shrinkage of painted models follows the physical filaments they print", "[EdgePaintedVase]")
{
    const PaintedVaseAutoGenerateOff auto_generate_off;
    // applied: the shrinkage percentage used, 0 for the "will not be used" mismatch.
    struct Case { Paint paint; const char *shrink; double applied; };
    const Case cases[] = {
        { Paint::None,                  "100%,90%,90%", 100. }, // as before: filament 1 only
        { Paint::Half,                  "100%,90%,90%", 0. },   // as before: filaments 1 and 2 differ
        { Paint::AllOverFilament2,      "100%,90%,90%", 90. },  // new: filament 2 only
        { Paint::AllOverFilaments2And3, "100%,90%,95%", 0. },   // as before: filaments 2 and 3 differ
        { Paint::AllOverFilaments2And3, "100%,90%,90%", 0. },   // as before: Edge keeps filament 1 for two painted filaments
        { Paint::AllOverMixedSlot,      "100%,90%,95%", 0. },   // the slot's components differ
        { Paint::AllOverMixedSlot,      "100%,90%,90%", 90. },  // the slot's components agree
    };
    for (const Case &c : cases) {
        DYNAMIC_SECTION(paint_name(c.paint) << ", shrinkage " << c.shrink)
        {
            const auto config = painted_vase_config(c.shrink, {});
            Print print;
            Model model;
            painted_cube(print, model, config, c.paint);
            print.apply(model, config);
            require_mixed_slot_is_2_and_3(print);
            std::vector<StringObjectException> warnings;
            const std::string error = print.validate(&warnings).string;
            INFO(error);
            REQUIRE(error.empty());
            CHECK(has_shrinkage_mismatch_warning(warnings) == (c.applied == 0.));
            print.set_status_silent();
            print.process();
            CHECK_THAT(middle_layer_width(print), Catch::Matchers::WithinAbs(c.applied > 0. ? 20. * 100. / c.applied : 20., 0.01));
        }
    }
}

TEST_CASE("Filament shrinkage of a painted-all-over model keeps an explicit sparse infill filament", "[EdgePaintedVase]")
{
    // The part's own sparse infill filament 1 outranks the paint (Orca #17314), so filaments 1 and 2 both print.
    const PaintedVaseAutoGenerateOff auto_generate_off;
    const auto config = painted_vase_config("100%,90%,90%", {});
    Print print;
    Model model;
    ModelVolume &volume = painted_cube(print, model, config, Paint::AllOverFilament2);
    volume.config.set("sparse_infill_filament", 1);
    print.apply(model, config);
    std::vector<StringObjectException> warnings;
    REQUIRE(print.validate(&warnings).string.empty());
    CHECK(has_shrinkage_mismatch_warning(warnings));
    print.set_status_silent();
    print.process();
    CHECK_THAT(middle_layer_width(print), Catch::Matchers::WithinAbs(20., 0.01));
}

TEST_CASE("Filament shrinkage of a painted-all-over model ignores an outer wall filament", "[EdgePaintedVase]")
{
    // The paint wins over the outer wall filament, so only filament 2 prints and its shrinkage applies.
    const PaintedVaseAutoGenerateOff auto_generate_off;
    const auto config = painted_vase_config("100%,90%,90%", {});
    Print print;
    Model model;
    ModelVolume &volume = painted_cube(print, model, config, Paint::AllOverFilament2);
    volume.config.set("outer_wall_filament", 1);
    print.apply(model, config);
    std::vector<StringObjectException> warnings;
    REQUIRE(print.validate(&warnings).string.empty());
    CHECK_FALSE(has_shrinkage_mismatch_warning(warnings));
    print.set_status_silent();
    print.process();
    CHECK_THAT(middle_layer_width(print), Catch::Matchers::WithinAbs(20. * 100. / 90., 0.01));
}
