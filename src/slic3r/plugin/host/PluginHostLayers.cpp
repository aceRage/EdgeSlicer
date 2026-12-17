#include "PluginHostLayers.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include "slic3r/plugin/PluginBindingUtils.hpp"

#include <libslic3r/BoundingBox.hpp>
#include <libslic3r/ClipperUtils.hpp>
#include <libslic3r/Layer.hpp>
#include <libslic3r/Print.hpp>

#include <boost/beast/core/detail/base64.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>

namespace py = pybind11;
using json   = nlohmann::json;

namespace Slic3r::plugin_layers {
namespace {

constexpr std::int64_t k_i32_min = (std::numeric_limits<std::int32_t>::min)();
constexpr std::int64_t k_i32_max = (std::numeric_limits<std::int32_t>::max)();

void put(std::string& out, std::int32_t v)
{
    const std::uint32_t u = static_cast<std::uint32_t>(v);
    const char          b[4] = {char(u & 0xff), char((u >> 8) & 0xff), char((u >> 16) & 0xff), char((u >> 24) & 0xff)};
    out.append(b, 4);
}

bool put_point(std::string& out, const Point& p)
{
    if (p.x() < k_i32_min || p.x() > k_i32_max || p.y() < k_i32_min || p.y() > k_i32_max)
        return false;
    put(out, static_cast<std::int32_t>(p.x()));
    put(out, static_cast<std::int32_t>(p.y()));
    return true;
}

bool put_ring(std::string& out, const Polygon& ring, std::uint64_t& points)
{
    put(out, static_cast<std::int32_t>(ring.points.size()));
    for (const Point& p : ring.points)
        if (!put_point(out, p))
            return false;
    points += ring.points.size();
    return true;
}

std::string to_base64(const std::string& raw)
{
    std::string out;
    out.resize(boost::beast::detail::base64::encoded_size(raw.size()));
    out.resize(boost::beast::detail::base64::encode(out.data(), raw.data(), raw.size()));
    return out;
}

bool from_base64(const std::string& text, std::string& raw)
{
    for (const char c : text)
        if (!(Slic3r::is_ascii_alnum(static_cast<unsigned char>(c)) || c == '+' || c == '/' || c == '='))
            return false;
    raw.resize(boost::beast::detail::base64::decoded_size(text.size()));
    // decode() stops at the padding and does not count it as read.
    std::size_t pad = 0;
    while (pad < 2 && pad < text.size() && text[text.size() - 1 - pad] == '=')
        ++pad;
    const auto r = boost::beast::detail::base64::decode(raw.data(), text.data(), text.size());
    if (r.second + pad != text.size())
        return false;
    raw.resize(r.first);
    return true;
}

struct Reader
{
    const std::string& raw;
    std::size_t        pos{0};
    bool get(std::int32_t& v)
    {
        if (pos + 4 > raw.size())
            return false;
        const auto* b = reinterpret_cast<const unsigned char*>(raw.data() + pos);
        v             = static_cast<std::int32_t>(std::uint32_t(b[0]) | (std::uint32_t(b[1]) << 8) | (std::uint32_t(b[2]) << 16) |
                                                  (std::uint32_t(b[3]) << 24));
        pos += 4;
        return true;
    }
};

json config_json(const ConfigBase& config)
{
    json out = json::object();
    for (const std::string& key : config.keys()) {
        try {
            out[key] = config.opt_serialize(key);
        } catch (...) {}
    }
    return out;
}

py::object json_config_value(const json& config, const std::string& key)
{
    const auto it = config.find(key);
    if (it == config.end() || !it->is_string())
        return py::none();
    return py::cast(it->get<std::string>());
}

py::list json_config_keys(const json& config)
{
    py::list out;
    for (auto it = config.begin(); it != config.end(); ++it)
        out.append(it.key());
    return out;
}

bool as_index(const json& v, std::size_t& out)
{
    if (!v.is_number_integer())
        return false;
    const auto n = v.get<std::int64_t>();
    if (n < 0)
        return false;
    out = static_cast<std::size_t>(n);
    return true;
}

void refresh_lslices_bboxes(Layer& l)
{
    l.lslices_bboxes.clear();
    l.lslices_bboxes.reserve(l.lslices.size());
    for (const ExPolygon& island : l.lslices)
        l.lslices_bboxes.emplace_back(get_extents(island));
}

} // namespace

bool encode_surfaces(const Surfaces& surfaces, std::string& out_base64, std::uint64_t* points)
{
    std::string   raw;
    std::uint64_t n = 0;
    put(raw, static_cast<std::int32_t>(surfaces.size()));
    for (const Surface& s : surfaces) {
        put(raw, static_cast<std::int32_t>(s.surface_type));
        put(raw, static_cast<std::int32_t>(1 + s.expolygon.holes.size()));
        if (!put_ring(raw, s.expolygon.contour, n))
            return false;
        for (const Polygon& hole : s.expolygon.holes)
            if (!put_ring(raw, hole, n))
                return false;
    }
    out_base64 = to_base64(raw);
    if (points != nullptr)
        *points += n;
    return true;
}

bool decode_surfaces(const std::string& base64, Surfaces& out, DecodeLimits& limits, std::string& error)
{
    out.clear();
    std::string raw;
    if (!from_base64(base64, raw)) {
        error = "slices are not valid base64";
        return false;
    }
    Reader       r{raw};
    std::int32_t n_surfaces = 0;
    if (!r.get(n_surfaces) || n_surfaces < 0 || static_cast<std::uint64_t>(n_surfaces) > raw.size() / 12) {
        error = "bad surface count";
        return false;
    }
    out.reserve(static_cast<std::size_t>(n_surfaces));
    for (std::int32_t i = 0; i < n_surfaces; ++i) {
        std::int32_t type = 0, n_rings = 0;
        if (!r.get(type) || !r.get(n_rings) || type < 0 || type >= static_cast<std::int32_t>(stCount) || n_rings < 1 ||
            static_cast<std::uint64_t>(n_rings) > raw.size() / 28) {
            error = "bad surface header";
            return false;
        }
        ExPolygon ex;
        for (std::int32_t k = 0; k < n_rings; ++k) {
            std::int32_t n_pts = 0;
            if (!r.get(n_pts) || n_pts < 3 || static_cast<std::uint64_t>(n_pts) > (raw.size() - r.pos) / 8) {
                error = "a ring has fewer than 3 points or is truncated";
                return false;
            }
            if (static_cast<std::uint64_t>(n_pts) > limits.max_points) {
                error = "the plugin returned far more points than it was given";
                return false;
            }
            limits.max_points -= static_cast<std::uint64_t>(n_pts);
            Polygon ring;
            ring.points.reserve(static_cast<std::size_t>(n_pts));
            for (std::int32_t p = 0; p < n_pts; ++p) {
                std::int32_t x = 0, y = 0;
                if (!r.get(x) || !r.get(y)) {
                    error = "truncated ring";
                    return false;
                }
                if (limits.bounded && (x < limits.lo_x || x > limits.hi_x || y < limits.lo_y || y > limits.hi_y)) {
                    error = "a point lies far outside the object";
                    return false;
                }
                ring.points.emplace_back(x, y);
            }
            if (k == 0)
                ex.contour = std::move(ring);
            else
                ex.holes.push_back(std::move(ring));
        }
        // Orientation as Slic3r keeps it: the contour counter-clockwise, the holes clockwise.
        const double area = ex.contour.area();
        if (area == 0.)
            continue;
        if (area < 0.)
            ex.contour.reverse();
        for (Polygon& hole : ex.holes)
            if (hole.area() > 0.)
                hole.reverse();
        out.emplace_back(static_cast<SurfaceType>(type), std::move(ex));
    }
    if (r.pos != raw.size()) {
        error = "trailing bytes after the slices";
        return false;
    }
    return true;
}

bool snapshot_object(const PrintObject& object, json& out, SnapshotMeta& meta, std::string& error)
{
    meta = SnapshotMeta{};
    const auto& layers = object.layers();
    if (layers.size() > k_max_layers) {
        error = "the object has too many layers for the sandboxed plugin helper";
        return false;
    }
    std::map<const PrintRegion*, std::size_t> region_index;
    json                                       print_regions = json::array();
    json                                       jl            = json::array();
    std::size_t                                bytes         = 0;
    for (const Layer* layer : layers) {
        if (layer->regions().size() > k_max_regions) {
            error = "a layer has too many regions for the sandboxed plugin helper";
            return false;
        }
        json regions = json::array();
        for (const LayerRegion* region : layer->regions()) {
            const PrintRegion* pr = &region->region();
            auto               it = region_index.find(pr);
            if (it == region_index.end()) {
                it = region_index.emplace(pr, print_regions.size()).first;
                print_regions.push_back(config_json(pr->config()));
            }
            std::string blob;
            if (!encode_surfaces(region->slices.surfaces, blob, &meta.input_points)) {
                error = "the object's coordinates are too large for the sandboxed plugin helper";
                return false;
            }
            bytes += blob.size();
            if (bytes > k_max_geometry_bytes) {
                error = "the object has too much geometry for the sandboxed plugin helper (over 14 MiB)";
                return false;
            }
            regions.push_back({{"print_region", it->second}, {"slices", std::move(blob)}});
        }
        meta.regions_per_layer.push_back(layer->regions().size());
        jl.push_back({{"print_z", layer->print_z}, {"slice_z", layer->slice_z}, {"height", layer->height}, {"regions", std::move(regions)}});
    }
    const BoundingBox bb = object.bounding_box();
    meta.min_x           = bb.min.x();
    meta.min_y           = bb.min.y();
    meta.max_x           = bb.max.x();
    meta.max_y           = bb.max.y();
    json trafo           = json::array();
    const auto& m        = object.trafo().matrix();
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            trafo.push_back(m(i, j));
    out = json{
        {"id", object.id().id},
        {"name", object.model_object() != nullptr ? object.model_object()->name : std::string()},
        {"model_object_id", object.model_object() != nullptr ? object.model_object()->id().id : 0},
        {"bbox", json::array({bb.min.x(), bb.min.y(), bb.max.x(), bb.max.y()})},
        {"trafo", std::move(trafo)},
        {"config", config_json(object.config())},
        {"print_regions", std::move(print_regions)},
        {"layers", std::move(jl)},
    };
    return true;
}

bool apply_result(PrintObject& object, const SnapshotMeta& meta, const json& result, ApplyStats& stats, std::string& error)
{
    stats = ApplyStats{};
    try {
        if (!result.is_object()) {
            error = "the plugin helper's geometry reply is not an object";
            return false;
        }
        const auto layers_it = result.find("layers");
        if (layers_it == result.end())
            return true; // nothing changed
        if (!layers_it->is_array() || layers_it->size() > meta.regions_per_layer.size()) {
            error = "bad layer list in the plugin helper's geometry reply";
            return false;
        }
        if (object.layers().size() != meta.regions_per_layer.size()) {
            error = "the object changed while the plugin ran";
            return false;
        }

        // A generous box around the object: a plugin may twist, wobble or grow a slice, never
        // move it to the other side of the bed.
        const std::int64_t span   = std::max<std::int64_t>(meta.max_x - meta.min_x, meta.max_y - meta.min_y);
        const std::int64_t margin = span + static_cast<std::int64_t>(scale_(100.));
        DecodeLimits       limits;
        limits.bounded    = true;
        limits.lo_x       = std::max<std::int64_t>(k_i32_min, meta.min_x - margin);
        limits.lo_y       = std::max<std::int64_t>(k_i32_min, meta.min_y - margin);
        limits.hi_x       = std::min<std::int64_t>(k_i32_max, meta.max_x + margin);
        limits.hi_y       = std::min<std::int64_t>(k_i32_max, meta.max_y + margin);
        limits.max_points = std::max<std::uint64_t>(meta.input_points * 8, meta.input_points + 2000000);

        struct Change
        {
            std::size_t layer, region;
            Surfaces    surfaces;
        };
        std::vector<Change>      changes;
        std::set<std::size_t>    remake;
        std::set<std::size_t>    seen_layers;
        for (const json& l : *layers_it) {
            std::size_t li = 0;
            if (!l.is_object() || !l.contains("index") || !as_index(l["index"], li)) {
                error = "bad layer entry in the plugin helper's geometry reply";
                return false;
            }
            if (li >= meta.regions_per_layer.size() || !seen_layers.insert(li).second) {
                error = "the plugin helper named a layer that does not exist (or twice)";
                return false;
            }
            const auto ms = l.find("make_slices");
            if (ms != l.end()) {
                if (!ms->is_boolean()) {
                    error = "bad make_slices flag";
                    return false;
                }
                if (ms->get<bool>())
                    remake.insert(li);
            }
            const auto regions = l.find("regions");
            if (regions == l.end())
                continue;
            if (!regions->is_array() || regions->size() > meta.regions_per_layer[li]) {
                error = "bad region list in the plugin helper's geometry reply";
                return false;
            }
            std::set<std::size_t> seen_regions;
            for (const json& r : *regions) {
                std::size_t ri = 0;
                if (!r.is_object() || !r.contains("index") || !as_index(r["index"], ri) || !r.contains("slices") ||
                    !r["slices"].is_string()) {
                    error = "bad region entry in the plugin helper's geometry reply";
                    return false;
                }
                if (ri >= meta.regions_per_layer[li] || !seen_regions.insert(ri).second) {
                    error = "the plugin helper named a region that does not exist (or twice)";
                    return false;
                }
                Change c{li, ri, {}};
                if (!decode_surfaces(r["slices"].get_ref<const std::string&>(), c.surfaces, limits, error)) {
                    error = "the plugin returned invalid slices: " + error;
                    return false;
                }
                changes.push_back(std::move(c));
            }
        }

        // Everything checked: apply.
        for (Change& c : changes) {
            Layer* layer = object.layers()[c.layer];
            layer->regions()[c.region]->slices.set(std::move(c.surfaces));
            ++stats.regions;
        }
        for (const std::size_t li : remake) {
            Layer* layer = object.layers()[li];
            layer->make_slices();
            refresh_lslices_bboxes(*layer);
            ++stats.layers_remade;
        }
        return true;
    } catch (const std::exception& ex) {
        error = std::string("the plugin helper's geometry reply could not be applied: ") + ex.what();
        return false;
    }
}

// ---- Helper side ---------------------------------------------------------------------------

void HostedLayer::make_slices()
{
    // As Layer::make_slices: the merged islands of every region's slices.
    Polygons all;
    for (const auto& region : regions)
        for (const Surface& s : region->slices.surfaces)
            polygons_append(all, to_polygons(s.expolygon));
    lslices            = union_ex(all);
    make_slices_called = true;
}

bool build_hosted_object(const json& snapshot, HostedPrintObject& out, std::string& error)
{
    try {
        out        = HostedPrintObject{};
        out.id     = snapshot.value("id", static_cast<std::uint64_t>(0));
        out.model_object.name = snapshot.value("name", std::string());
        out.model_object.id   = snapshot.value("model_object_id", static_cast<std::uint64_t>(0));
        const json& bbox      = snapshot.at("bbox");
        for (std::size_t i = 0; i < 4; ++i)
            out.bbox[i] = bbox.at(i).get<std::int64_t>();
        const json& trafo = snapshot.at("trafo");
        for (std::size_t i = 0; i < 16 && i < trafo.size(); ++i)
            out.trafo[i] = trafo.at(i).get<double>();
        out.config = snapshot.value("config", json::object());
        for (const json& pr : snapshot.at("print_regions"))
            out.print_regions.push_back(HostedPrintRegion{pr.is_object() ? pr : json::object()});
        DecodeLimits limits;
        limits.max_points = (std::numeric_limits<std::uint64_t>::max)();
        const json& layers = snapshot.at("layers");
        for (std::size_t li = 0; li < layers.size(); ++li) {
            const json& l     = layers[li];
            auto        layer = std::make_unique<HostedLayer>();
            layer->index      = li;
            layer->print_z    = l.at("print_z").get<double>();
            layer->slice_z    = l.at("slice_z").get<double>();
            layer->height     = l.at("height").get<double>();
            const json& rs    = l.at("regions");
            for (std::size_t ri = 0; ri < rs.size(); ++ri) {
                auto region          = std::make_unique<HostedLayerRegion>();
                region->index        = ri;
                region->print_region = rs[ri].at("print_region").get<std::size_t>();
                if (region->print_region >= out.print_regions.size()) {
                    error = "bad print region index";
                    return false;
                }
                region->original = rs[ri].at("slices").get<std::string>();
                if (!decode_surfaces(region->original, region->slices.surfaces, limits, error))
                    return false;
                region->layer  = layer.get();
                region->object = &out;
                layer->regions.push_back(std::move(region));
            }
            out.layers.push_back(std::move(layer));
        }
        for (std::size_t i = 0; i < out.layers.size(); ++i) {
            out.layers[i]->lower = i > 0 ? out.layers[i - 1].get() : nullptr;
            out.layers[i]->upper = i + 1 < out.layers.size() ? out.layers[i + 1].get() : nullptr;
            // lslices as the live layer has them after slicing.
            Polygons all;
            for (const auto& region : out.layers[i]->regions)
                for (const Surface& s : region->slices.surfaces)
                    polygons_append(all, to_polygons(s.expolygon));
            out.layers[i]->lslices = union_ex(all);
        }
        return true;
    } catch (const std::exception& ex) {
        error = std::string("bad layer snapshot: ") + ex.what();
        return false;
    }
}

json hosted_result(const HostedPrintObject& object)
{
    json layers = json::array();
    for (const auto& layer : object.layers) {
        json regions = json::array();
        for (const auto& region : layer->regions) {
            std::string now;
            if (!encode_surfaces(region->slices.surfaces, now))
                throw std::runtime_error("a slice point lies outside the coordinate range");
            if (now != region->original)
                regions.push_back({{"index", region->index}, {"slices", std::move(now)}});
        }
        if (regions.empty() && !layer->make_slices_called)
            continue;
        json entry = {{"index", layer->index}, {"make_slices", layer->make_slices_called}};
        if (!regions.empty())
            entry["regions"] = std::move(regions);
        layers.push_back(std::move(entry));
    }
    return json{{"layers", std::move(layers)}};
}

void register_bindings(py::module_& host)
{
    py::class_<HostedModelObject, std::unique_ptr<HostedModelObject, py::nodelete>>(
        host, "HostedModelObject", "The source object of a HostedPrintObject: its name and id only (no mesh crosses to the helper).")
        .def_readonly("name", &HostedModelObject::name)
        .def("id", [](const HostedModelObject& m) { return m.id; });

    py::class_<HostedPrintRegion, std::unique_ptr<HostedPrintRegion, py::nodelete>>(host, "HostedPrintRegion")
        .def("config_keys", [](const HostedPrintRegion& r) { return json_config_keys(r.config); })
        .def("config_value", [](const HostedPrintRegion& r, const std::string& key) { return json_config_value(r.config, key); },
             py::arg("key"));

    py::class_<HostedLayerRegion, std::unique_ptr<HostedLayerRegion, py::nodelete>>(
        host, "HostedLayerRegion", "A LayerRegion of a HostedPrintObject. Edit slices as on a live region; EdgeSlicer applies the edits.")
        .def_readonly("slices", &HostedLayerRegion::slices)
        .def_readonly("fill_surfaces", &HostedLayerRegion::fill_surfaces)
        .def("layer", [](HostedLayerRegion& r) -> HostedLayer* { return r.layer; }, py::return_value_policy::reference)
        .def("region",
             [](HostedLayerRegion& r) -> HostedPrintRegion* { return &r.object->print_regions[r.print_region]; },
             py::return_value_policy::reference)
        .def("config_value",
             [](const HostedLayerRegion& r, const std::string& key) {
                 return json_config_value(r.object->print_regions[r.print_region].config, key);
             },
             py::arg("key"));

    py::class_<HostedLayer, std::unique_ptr<HostedLayer, py::nodelete>>(host, "HostedLayer")
        .def_readonly("print_z", &HostedLayer::print_z)
        .def_readonly("slice_z", &HostedLayer::slice_z)
        .def_readonly("height", &HostedLayer::height)
        .def_property_readonly("upper_layer", [](HostedLayer& l) { return l.upper; }, py::return_value_policy::reference)
        .def_property_readonly("lower_layer", [](HostedLayer& l) { return l.lower; }, py::return_value_policy::reference)
        .def("regions",
             [](py::object self) {
                 HostedLayer& l = self.cast<HostedLayer&>();
                 py::list     out;
                 for (auto& r : l.regions)
                     out.append(py::cast(r.get(), py::return_value_policy::reference_internal, self));
                 return out;
             })
        .def("make_slices", &HostedLayer::make_slices,
             "Re-derive lslices from the region slices; EdgeSlicer redoes it on the live layer.")
        .def("lslices", [](py::object self) {
            HostedLayer& l = self.cast<HostedLayer&>();
            py::list     out;
            for (ExPolygon& e : l.lslices)
                out.append(py::cast(&e, py::return_value_policy::reference_internal, self));
            return out;
        });

    py::class_<HostedPrintObject, std::unique_ptr<HostedPrintObject, py::nodelete>>(
        host, "HostedPrintObject",
        "ctx.object at Step.posSlice for a plugin in the sandboxed helper: a copy of the object's layers and "
        "region slices. Edits to region.slices (and layer.make_slices()) are checked and applied in EdgeSlicer.")
        .def("id", [](const HostedPrintObject& o) { return o.id; })
        .def("layers",
             [](py::object self) {
                 HostedPrintObject& o = self.cast<HostedPrintObject&>();
                 py::list           out;
                 for (auto& l : o.layers)
                     out.append(py::cast(l.get(), py::return_value_policy::reference_internal, self));
                 return out;
             })
        .def("support_layers", [](const HostedPrintObject&) { return py::list(); },
             "Always empty: support is generated after posSlice.")
        .def("model_object", [](HostedPrintObject& o) -> HostedModelObject* { return &o.model_object; },
             py::return_value_policy::reference_internal)
        .def("bounding_box", [](const HostedPrintObject& o) { return py::make_tuple(o.bbox[0], o.bbox[1], o.bbox[2], o.bbox[3]); })
        .def("trafo",
             [](const HostedPrintObject& o) {
                 Transform3d t;
                 for (int i = 0; i < 4; ++i)
                     for (int j = 0; j < 4; ++j)
                         t.matrix()(i, j) = o.trafo[static_cast<std::size_t>(i * 4 + j)];
                 return mat4_to_numpy(t);
             })
        .def("config_keys", [](const HostedPrintObject& o) { return json_config_keys(o.config); })
        .def("config_value", [](const HostedPrintObject& o, const std::string& key) { return json_config_value(o.config, key); },
             py::arg("key"));
}

} // namespace Slic3r::plugin_layers
