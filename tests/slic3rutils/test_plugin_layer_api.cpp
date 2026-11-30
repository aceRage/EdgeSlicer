// Proxied layer geometry (2026-11-29): a slicing-pipeline plugin in edge-plugin-host runs on
// Step.posSlice through a copy of the object's layers; EdgeSlicer checks the edits and applies them,
// all or nothing. The helper is untrusted input. Only fixture plugins written here run.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/host/PluginHostLayers.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>

#include <libslic3r/ClipperUtils.hpp>
#include <libslic3r/GCode/PostProcessor.hpp>
#include <libslic3r/LifecycleEvents.hpp>
#include <libslic3r/Layer.hpp>
#include <libslic3r/Model.hpp>
#include <libslic3r/Print.hpp>
#include <libslic3r/PrintConfig.hpp>
#include <libslic3r/TriangleMesh.hpp>

#include <boost/beast/core/detail/base64.hpp>
#include <boost/filesystem.hpp>

#include <chrono>
#include <cmath>
#include <fstream>
#include <iterator>
#include <string>

using namespace Slic3r;
namespace fs = boost::filesystem;
using json   = nlohmann::json;
namespace pl = Slic3r::plugin_layers;

namespace {

ExPolygon square(coord_t x0, coord_t y0, coord_t size)
{
    ExPolygon e;
    e.contour.points = {Point(x0, y0), Point(x0 + size, y0), Point(x0 + size, y0 + size), Point(x0, y0 + size)};
    return e;
}

std::string raw_blob(const std::vector<std::int32_t>& values)
{
    std::string raw;
    for (const std::int32_t v : values) {
        const std::uint32_t u = static_cast<std::uint32_t>(v);
        raw.push_back(char(u & 0xff));
        raw.push_back(char((u >> 8) & 0xff));
        raw.push_back(char((u >> 16) & 0xff));
        raw.push_back(char((u >> 24) & 0xff));
    }
    std::string out;
    out.resize(boost::beast::detail::base64::encoded_size(raw.size()));
    out.resize(boost::beast::detail::base64::encode(out.data(), raw.data(), raw.size()));
    return out;
}

pl::DecodeLimits open_limits()
{
    pl::DecodeLimits limits;
    limits.max_points = 1000000;
    return limits;
}

void init_print_cube(Print& print, Model& model, const DynamicPrintConfig& config_in)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.apply(config_in);
    ModelObject* object = model.add_object();
    object->name        = "cube";
    object->add_volume(make_cube(20, 20, 20));
    object->add_instance();
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
}

double layer_area_mm2(const Layer& layer)
{
    double a = 0;
    for (const ExPolygon& e : layer.lslices)
        a += e.area();
    return a * SCALING_FACTOR * SCALING_FACTOR;
}

double region_area_mm2(const Layer& layer)
{
    double a = 0;
    for (const LayerRegion* r : layer.regions())
        for (const Surface& s : r->slices.surfaces)
            a += s.expolygon.area();
    return a * SCALING_FACTOR * SCALING_FACTOR;
}

} // namespace

TEST_CASE("Layer API: slices survive the round trip, oriented as Slic3r keeps them", "[PluginLayers]")
{
    ExPolygon outer = square(0, 0, scale_(10.));
    Polygon   hole  = square(scale_(2.), scale_(2.), scale_(2.)).contour; // counter-clockwise: wrong for a hole
    outer.holes.push_back(hole);
    Surfaces in;
    in.emplace_back(stInternal, outer);
    in.emplace_back(stTop, square(scale_(20.), 0, scale_(3.)));
    in.back().expolygon.contour.reverse(); // clockwise contour: made counter-clockwise

    std::string   blob;
    std::uint64_t points = 0;
    REQUIRE(pl::encode_surfaces(in, blob, &points));
    CHECK(points == 12);

    Surfaces         out;
    pl::DecodeLimits limits = open_limits();
    std::string      error;
    REQUIRE(pl::decode_surfaces(blob, out, limits, error));
    REQUIRE(out.size() == 2);
    CHECK(out[0].surface_type == stInternal);
    CHECK(out[1].surface_type == stTop);
    CHECK(out[0].expolygon.contour.area() > 0);
    REQUIRE(out[0].expolygon.holes.size() == 1);
    CHECK(out[0].expolygon.holes[0].area() < 0);
    CHECK(out[1].expolygon.contour.area() > 0);
    CHECK(limits.max_points == 1000000 - 12);

    // A coordinate that does not fit the wire format is refused, never truncated.
    Surfaces too_far;
    too_far.emplace_back(stInternal, square(coord_t(3000000000LL), 0, 10));
    CHECK_FALSE(pl::encode_surfaces(too_far, blob));
}

TEST_CASE("Layer API: hostile slices are refused", "[PluginLayers]")
{
    const auto refused = [](const std::string& blob, pl::DecodeLimits limits) {
        Surfaces    out;
        std::string error;
        const bool  ok = pl::decode_surfaces(blob, out, limits, error);
        INFO(error);
        return !ok && !error.empty();
    };
    const std::vector<std::int32_t> good = {1, int(stInternal), 1, 3, 0, 0, 100, 0, 0, 100};
    Surfaces                        out;
    std::string                     error;
    pl::DecodeLimits                limits = open_limits();
    REQUIRE(pl::decode_surfaces(raw_blob(good), out, limits, error));

    CHECK(refused("not base64 !!", open_limits()));
    CHECK(refused(raw_blob({1, int(stCount), 1, 3, 0, 0, 100, 0, 0, 100}), open_limits()));  // unknown surface type
    CHECK(refused(raw_blob({1, -1, 1, 3, 0, 0, 100, 0, 0, 100}), open_limits()));
    CHECK(refused(raw_blob({1, int(stInternal), 1, 2, 0, 0, 100, 0}), open_limits()));       // two points
    CHECK(refused(raw_blob({1, int(stInternal), 0}), open_limits()));                        // no ring
    CHECK(refused(raw_blob({1, int(stInternal), 1, 3, 0, 0, 100, 0}), open_limits()));       // truncated
    CHECK(refused(raw_blob({1, int(stInternal), 1, 3, 0, 0, 100, 0, 0, 100, 7}), open_limits())); // trailing
    CHECK(refused(raw_blob({-5}), open_limits()));
    CHECK(refused(raw_blob({2000000000}), open_limits()));                                   // absurd count
    pl::DecodeLimits few = open_limits();
    few.max_points       = 2;
    CHECK(refused(raw_blob(good), few));
    pl::DecodeLimits boxed = open_limits();
    boxed.bounded          = true;
    boxed.lo_x = boxed.lo_y = 0;
    boxed.hi_x = boxed.hi_y = 50;
    CHECK(refused(raw_blob(good), boxed));
}

TEST_CASE("Layer API: a snapshot goes to the helper and its edits come back, all or nothing", "[PluginLayers]")
{
    Print print;
    Model model;
    init_print_cube(print, model, DynamicPrintConfig());
    REQUIRE_NOTHROW(print.process());
    REQUIRE(print.objects().size() == 1);
    PrintObject& object = const_cast<PrintObject&>(*print.objects().front());
    REQUIRE(object.layers().size() > 3);

    json             snapshot;
    pl::SnapshotMeta meta;
    std::string      error;
    REQUIRE(pl::snapshot_object(object, snapshot, meta, error));
    CHECK(meta.regions_per_layer.size() == object.layers().size());
    CHECK(meta.input_points > 0);
    CHECK(snapshot["name"] == "cube");

    // What the helper does: build the copy, edit it like a plugin, report the changes.
    pl::HostedPrintObject hosted;
    REQUIRE(pl::build_hosted_object(snapshot, hosted, error));
    REQUIRE(hosted.layers.size() == object.layers().size());
    CHECK(pl::hosted_result(hosted)["layers"].empty()); // nothing edited, nothing to send

    const double before_region = region_area_mm2(*object.layers()[2]);
    const double before_island = layer_area_mm2(*object.layers()[2]);
    {
        pl::HostedLayer& layer = *hosted.layers[2];
        for (auto& region : layer.regions) {
            Surfaces shrunk;
            for (const Surface& s : region->slices.surfaces)
                for (const ExPolygon& e : offset_ex(s.expolygon, -scale_(1.)))
                    shrunk.emplace_back(s.surface_type, e);
            region->slices.set(std::move(shrunk));
        }
        layer.make_slices();
    }
    const json edits = pl::hosted_result(hosted);
    REQUIRE(edits["layers"].size() == 1);
    CHECK(edits["layers"][0]["index"] == 2);
    CHECK(edits["layers"][0]["make_slices"] == true);

    SECTION("a hostile reply changes nothing")
    {
        const auto refused = [&](json bad) {
            pl::ApplyStats stats;
            std::string    why;
            const bool     ok = pl::apply_result(object, meta, bad, stats, why);
            INFO(why);
            return !ok && !why.empty() && stats.regions == 0;
        };
        json bad = edits;
        bad["layers"][0]["index"] = static_cast<int>(object.layers().size());
        CHECK(refused(bad));
        bad = edits;
        bad["layers"].push_back(edits["layers"][0]); // the same layer twice
        CHECK(refused(bad));
        bad = edits;
        bad["layers"][0]["regions"][0]["index"] = 99;
        CHECK(refused(bad));
        bad = edits;
        bad["layers"][0]["regions"][0]["slices"] = raw_blob({1, int(stInternal), 1, 3, 0, 0, 2000000000, 0, 0, 2000000000});
        CHECK(refused(bad)); // far outside the object
        bad = edits;
        bad["layers"][0]["make_slices"] = "yes";
        CHECK(refused(bad));
        bad = edits;
        bad["layers"][0]["index"] = -1;
        CHECK(refused(bad));
        CHECK(refused(json::array()));
        // A good edit next to a bad one is not applied either.
        bad = edits;
        json second = edits["layers"][0];
        second["index"] = 3;
        second["regions"][0]["slices"] = "!!";
        bad["layers"].push_back(second);
        CHECK(refused(bad));
        CHECK(region_area_mm2(*object.layers()[2]) == Approx(before_region));
        CHECK(layer_area_mm2(*object.layers()[2]) == Approx(before_island));
    }
    SECTION("a valid reply is applied and the islands re-made")
    {
        pl::ApplyStats stats;
        REQUIRE(pl::apply_result(object, meta, edits, stats, error));
        CHECK(stats.regions >= 1);
        CHECK(stats.layers_remade == 1);
        CHECK(region_area_mm2(*object.layers()[2]) < before_region - 50.); // 20x20 -> 18x18
        CHECK(layer_area_mm2(*object.layers()[2]) == Approx(18. * 18.).margin(2.));
        CHECK(object.layers()[2]->lslices_bboxes.size() == object.layers()[2]->lslices.size());
        CHECK(region_area_mm2(*object.layers()[3]) == Approx(before_region).margin(1.)); // untouched
    }
}

namespace {

struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"plugin-layers-python"};
    bool          initialized = false;

    ScopedPluginManager() { initialized = PluginManager::instance().initialize(); }
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

struct HelperImport
{
    HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

// Orca's "Inset Every Slice" sample, trimmed: insets every slice at Step.posSlice, then calls
// make_slices(). It also proves it ran in the helper.
const char* const INSET_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Layers Inset"
# type = "slicing-pipeline"
# ///
import os, orca

class Inset(orca.slicing.SlicingPipelineCapabilityBase):
    def get_name(self):
        return "LayersInset"
    def execute(self, ctx):
        if ctx.step != orca.slicing.Step.posSlice or ctx.object is None:
            return orca.ExecutionResult.success()
        d = int(round(1.0 / orca.slicing.unscale(1)))
        for layer in ctx.object.layers():
            for region in layer.regions():
                by_type = {}
                for surface in region.slices.surfaces:
                    shrunk = surface.expolygon.offset(-d)
                    if shrunk:
                        by_type.setdefault(surface.surface_type, []).extend(shrunk)
                items = list(by_type.items())
                if not items:
                    continue
                region.slices.set(items[0][1], items[0][0])
                for st, ex in items[1:]:
                    region.slices.append(ex, st)
            layer.make_slices()
        name = ctx.object.model_object().name
        return orca.ExecutionResult.success("inset %s in pid %d" % (name, os.getpid()))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Inset)
)PY";

const char* const RAISE_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Layers Raise"
# type = "slicing-pipeline"
# ///
import orca

class Boom(orca.slicing.SlicingPipelineCapabilityBase):
    def get_name(self):
        return "LayersBoom"
    def execute(self, ctx):
        if ctx.step == orca.slicing.Step.posSlice:
            for layer in ctx.object.layers():
                for region in layer.regions():
                    region.slices.clear()
            raise RuntimeError("layers-boom")
        return orca.ExecutionResult.success()

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Boom)
)PY";

void write_plugin(const ScopedDataDir& data_dir_guard, const std::string& stem, const std::string& source)
{
    const fs::path plugin_dir = data_dir_guard.plugins_dir() / stem;
    fs::create_directories(plugin_dir);
    std::ofstream out((plugin_dir / (stem + ".py")).string(), std::ios::binary);
    out << source;
}

bool load_hosted(PluginManager& manager, const std::string& plugin_key, std::string& error)
{
    if (!approve_plugin_for_test(plugin_key, error))
        return false;
    manager.load_plugin(plugin_key, /*skip_deps=*/true);
    if (!manager.wait_for_plugin_load(plugin_key, std::chrono::seconds(150), error))
        return false;
    for (const auto& cap : manager.get_plugin_capabilities(plugin_key, PluginCapabilityType::Unknown, false))
        if (plugin_import::as_hosted(cap.get()) == nullptr) {
            error = "the fixture was imported in-process";
            return false;
        }
    return true;
}

DynamicPrintConfig pipeline_config(const std::string& cap, const std::string& plugin_key)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings({cap}));
    config.set_key_value("plugins", new ConfigOptionStrings({plugin_key + ";;" + cap}));
    return config;
}

} // namespace

TEST_CASE("Layer API: a hosted posSlice plugin edits the slices through the helper", "[PluginLayers][PluginIpc][Python]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-layers-inset");
    write_plugin(data_dir_guard, "Layers_Inset", INSET_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_hosted(manager, "Layers_Inset", error));

    Print plain_print;
    Model plain_model;
    init_print_cube(plain_print, plain_model, DynamicPrintConfig());
    plain_print.process();

    Print print;
    Model model;
    init_print_cube(print, model, pipeline_config("LayersInset", "Layers_Inset"));
    REQUIRE_NOTHROW(print.process());
    const Layer& plain = *plain_print.objects().front()->layers()[3];
    const Layer& inset = *print.objects().front()->layers()[3];
    CHECK(layer_area_mm2(plain) == Approx(400.).margin(4.));
    CHECK(layer_area_mm2(inset) == Approx(324.).margin(4.));
    manager.unload_plugin("Layers_Inset");
}

TEST_CASE("Layer API: a hosted plugin that raises fails the slice and changes nothing", "[PluginLayers][PluginIpc][Python]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-layers-raise");
    write_plugin(data_dir_guard, "Layers_Raise", RAISE_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_hosted(manager, "Layers_Raise", error));

    Print print;
    Model model;
    init_print_cube(print, model, pipeline_config("LayersBoom", "Layers_Raise"));
    try {
        print.process();
        FAIL("expected SlicingError");
    } catch (const SlicingError& err) {
        CHECK(std::string(err.what()).find("layers-boom") != std::string::npos);
    }
    for (const Layer* layer : print.objects().front()->layers())
        CHECK(region_area_mm2(*layer) > 300.); // the cleared copy never reached the live layers
    manager.unload_plugin("Layers_Raise");
}

namespace {

// A lifecycle listener that writes to its own storage, like plugon_samples/edge_event_logger.py.
const char* const LISTENER_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Layers Listener"
# type = "script"
# ///
import os, orca

class Listen(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "LayersListen"
    def execute(self):
        return orca.ExecutionResult.success("ok")
    def on_lifecycle_event(self, event, ctx):
        with open(os.path.join(orca.host.plugin.storage(), "events.log"), "a", encoding="utf-8") as f:
            f.write(event.name + "\n")

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Listen)
)PY";

} // namespace

// Owner hand test 2026-11-29: a geometry plugin also runs at psGCodePostProcess (Orca runs a
// pipeline capability at every step), and with a listening plugin active its G-code staging in
// its own storage failed ("failed to stage G-code in plugin host scratch"), as did the
// listener's own log writes: a second live helper had taken the first one's folder grants.
TEST_CASE("Layer API: posSlice, events and post-process of hosted plugins all keep their storage", "[PluginLayers][PluginIpc][Python]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-layers-mixed");
    write_plugin(data_dir_guard, "Layers_Inset", INSET_SOURCE);
    write_plugin(data_dir_guard, "Layers_Listener", LISTENER_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_hosted(manager, "Layers_Inset", error));
    REQUIRE(load_hosted(manager, "Layers_Listener", error));

    for (int round = 0; round < 2; ++round) {
        Print print;
        Model model;
        const DynamicPrintConfig config = pipeline_config("LayersInset", "Layers_Inset");
        init_print_cube(print, model, config);
        REQUIRE_NOTHROW(print.process());
        CHECK(layer_area_mm2(*print.objects().front()->layers()[3]) == Approx(324.).margin(4.));

        LifecycleEventContext ctx;
        ctx.name = "cube";
        fire_lifecycle_event(LifecycleEvent::SliceGeometryFinished, ctx);
        REQUIRE(plugin_ipc::PluginHostClient::instance().wait_lifecycle_events_idle_for_testing(std::chrono::seconds(60)));

        ScopedTemporaryDir gcode_dir("layers-mixed-gcode");
        const fs::path     gcode = gcode_dir.path() / "cube.gcode";
        {
            std::ofstream out(gcode.string(), std::ios::binary);
            out << "G1 X1\n";
        }
        DynamicPrintConfig pp = DynamicPrintConfig::full_print_config();
        pp.apply(config);
        std::string path   = gcode.string();
        std::string output = gcode.string();
        INFO("round " << round);
        CHECK_NOTHROW(run_post_process_scripts(path, false, "File", output, pp));
    }
    std::ifstream log((fs::path(manager.get_storage_dir("Layers_Listener")) / "events.log").string());
    const std::string events((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
    CHECK(events.find("SliceGeometryFinished") != std::string::npos);
    manager.unload_plugin("Layers_Listener");
    manager.unload_plugin("Layers_Inset");
}
