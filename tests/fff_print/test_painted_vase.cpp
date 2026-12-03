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
        else if (cmd.size() > 1 && cmd[0] == 'T' && std::isdigit(static_cast<unsigned char>(cmd[1])))
            tool = std::atoi(cmd.data() + 1);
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
