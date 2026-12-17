#pragma once

// Proxied layer geometry (2026-11-29): a slicing-pipeline plugin in edge-plugin-host runs on
// Step.posSlice without the live Print crossing the process boundary.
//
//   EdgeSlicer (slicing thread)                 edge-plugin-host
//   snapshot_object(PrintObject) ------------>  build_hosted_object -> ctx.object is a HostedPrintObject
//                                               plugin.execute(ctx) edits region.slices like in-process
//   apply_result(PrintObject) <--------------  hosted_result: the regions that changed, and the
//   (validated first, all or nothing)            layers whose make_slices() the plugin called
//
// Only what Orca's posSlice samples use crosses: per layer print_z / slice_z / height, per region
// its typed slices (SurfaceCollection) and its resolved config, the object's id, name, bounding
// box, transformation and config. Perimeters, fills, support layers and meshes do not.
//
// Wire format of one region's slices: base64 of little-endian int32 values,
//   n_surfaces, then per surface: surface_type, n_rings, then per ring (contour first, then the
//   holes): n_points, x0, y0, x1, y1, ...
// in scaled coordinates. An object whose coordinates do not fit in int32, or whose encoded
// geometry exceeds k_max_geometry_bytes, is refused before anything is sent.

#include <libslic3r/ExPolygon.hpp>
#include <libslic3r/Surface.hpp>
#include <libslic3r/SurfaceCollection.hpp>

#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pybind11 {
class module_;
}

namespace Slic3r {
class PrintObject;
} // namespace Slic3r

namespace Slic3r::plugin_layers {

inline constexpr std::size_t k_max_geometry_bytes = 14u * 1024u * 1024u;
inline constexpr std::size_t k_max_layers         = 100000;
inline constexpr std::size_t k_max_regions        = 256;

// What EdgeSlicer remembers about a snapshot, to check the reply against.
struct SnapshotMeta
{
    std::vector<std::size_t> regions_per_layer;
    std::uint64_t            input_points{0};
    std::int64_t             min_x{0}, min_y{0}, max_x{0}, max_y{0};
};

// Encoding of one region's slices; false when a coordinate does not fit in int32.
bool        encode_surfaces(const Surfaces& surfaces, std::string& out_base64, std::uint64_t* points = nullptr);
// Strict decoding: known surface types, at least 3 points per ring, at most `max_points` points
// in total (decremented), every point inside [lo, hi] when `bounded`. Contours are made
// counter-clockwise and holes clockwise; a surface whose contour has no area is dropped.
struct DecodeLimits
{
    std::uint64_t max_points{0};
    bool          bounded{false};
    std::int64_t  lo_x{0}, lo_y{0}, hi_x{0}, hi_y{0};
};
bool decode_surfaces(const std::string& base64, Surfaces& out, DecodeLimits& limits, std::string& error);

// EdgeSlicer: the posSlice snapshot of `object`. False (with a reason for the person) when the
// object cannot be sent: too many layers or regions, coordinates outside int32, too much geometry.
bool snapshot_object(const PrintObject& object, nlohmann::json& out, SnapshotMeta& meta, std::string& error);

// EdgeSlicer: checks the helper's reply against the snapshot and only then applies it: the
// changed regions' slices replaced, make_slices() (and the island bounding boxes) redone on the
// layers the plugin asked for. Nothing is applied when any part is invalid. Never throws.
struct ApplyStats
{
    std::size_t regions{0};
    std::size_t layers_remade{0};
};
bool apply_result(PrintObject& object, const SnapshotMeta& meta, const nlohmann::json& result, ApplyStats& stats, std::string& error);

// ---- Helper side ---------------------------------------------------------------------------

struct HostedPrintObject;
struct HostedLayer;

struct HostedPrintRegion
{
    nlohmann::json config = nlohmann::json::object(); // key -> serialized value
};

struct HostedModelObject
{
    std::string   name;
    std::uint64_t id{0};
};

struct HostedLayerRegion
{
    std::size_t        index{0};
    std::size_t        print_region{0};
    SurfaceCollection  slices;
    SurfaceCollection  fill_surfaces; // empty at posSlice
    std::string        original; // encoded slices as received, to tell what changed
    HostedLayer*       layer{nullptr};
    HostedPrintObject* object{nullptr};
};

struct HostedLayer
{
    // Owns its regions: never copied (MSVC instantiates the copy otherwise).
    HostedLayer()                              = default;
    HostedLayer(const HostedLayer&)            = delete;
    HostedLayer& operator=(const HostedLayer&) = delete;
    HostedLayer(HostedLayer&&)                 = default;
    HostedLayer& operator=(HostedLayer&&)      = default;

    std::size_t                                     index{0};
    double                                          print_z{0}, slice_z{0}, height{0};
    std::vector<std::unique_ptr<HostedLayerRegion>> regions;
    ExPolygons                                      lslices;
    bool                                            make_slices_called{false};
    HostedLayer*                                    upper{nullptr};
    HostedLayer*                                    lower{nullptr};
    void                                            make_slices();
};

struct HostedPrintObject
{
    HostedPrintObject()                                    = default;
    HostedPrintObject(const HostedPrintObject&)            = delete;
    HostedPrintObject& operator=(const HostedPrintObject&) = delete;
    HostedPrintObject(HostedPrintObject&&)                 = default;
    HostedPrintObject& operator=(HostedPrintObject&&)      = default;

    std::uint64_t                             id{0};
    HostedModelObject                         model_object;
    std::array<std::int64_t, 4>               bbox{{0, 0, 0, 0}};
    std::array<double, 16>                    trafo{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}};
    nlohmann::json                            config = nlohmann::json::object();
    std::vector<HostedPrintRegion>            print_regions;
    std::vector<std::unique_ptr<HostedLayer>> layers;
};

bool           build_hosted_object(const nlohmann::json& snapshot, HostedPrintObject& out, std::string& error);
// The regions that differ from what was received, and the layers whose make_slices() ran.
nlohmann::json hosted_result(const HostedPrintObject& object);

// orca.host.HostedPrintObject / HostedLayer / HostedLayerRegion / HostedPrintRegion /
// HostedModelObject: the same methods as PrintObject / Layer / LayerRegion that the posSlice
// samples use, so a plugin cannot tell the difference.
void register_bindings(pybind11::module_& host);

} // namespace Slic3r::plugin_layers
