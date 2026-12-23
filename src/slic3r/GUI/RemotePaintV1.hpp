#pragma once

// Tablet paint sessions, read side (`paint_v1`, pen colouring phase H1): the JSON and the binary
// bodies of GET /api/paint/objects, POST /api/paint/sessions and GET /api/paint/sessions/{id}[/mesh,
// /paint]. wx-free on purpose, like RemoteSliceV1: the GUI thread only takes an ObjectSnapshot (the
// volumes' shared meshes and a copy of their paint), and everything below - hashing, encoding, the
// JSON - runs off it, so tests/slic3rutils/paint_v1_tests.cpp drives it with a plain Model and the
// app's fixtures (EdgeSlicerApp tools/paint_v1/fixtures/hub) are exactly what the hub sends.
//
// The app paints with its own model (EdgeSlicerApp docs/paint_wire_v0.md): it needs one volume's
// mesh in the hub's own triangle order, the PC's current painting to draw, the palette and the
// transforms. The formats are the ones spike S1 measured (memo 2026-11-01):
//
//   mesh  (application/x-edgeslicer-psmesh), little-endian:
//     "PSM1"  uint32 vertex count  uint32 triangle count
//     vertex count x 3 float32 (x, y, z in the volume's own mesh space, mm)
//     triangle count x 3 uint32 (vertex indices)
//   The mesh hash is SHA-256 (lowercase hex) of everything after the 12-byte header.
//
//   apply (H2: POST /r/<token>/i/<pid>/paint/<session>/apply, spooled by the hub), little-endian: the
//   tablet's paint as paint wire trees (EdgeSlicerApp docs/paint_wire_v0.md), only the triangles it
//   touched, against the revision it painted on:
//     "PSA1"  16 bytes revision (ASCII hex)  uint32 volume count
//     per volume: uint32 volume index  uint32 triangle count  64 bytes mesh hash (ASCII hex)
//                 uint32 tree count, then per tree (ascending triangles): uint32 triangle, uint32 n, n bytes
//
//   paint (application/x-edgeslicer-pspaint), little-endian: the PC's painting as the app draws it,
//   per filament state the painted sub-triangles and the original triangle each came from
//   (TriangleSelector::get_facets_strict). State 0 (unpainted) is not listed.
//     "PSP1"  uint32 state count
//     per state: uint32 state  uint32 sub-triangle count n
//                n x 9 float32 (three corners, mesh space)   n x uint32 (original triangle)

#include "libslic3r/Airbrush/AirbrushSession.hpp"
#include "libslic3r/PaintWire.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r {

class DynamicPrintConfig;
class ModelObject;
class TriangleMesh;
enum class ModelVolumeType : int;

namespace GUI {
namespace PaintV1 {

// What /pair `features` gains: "paint_v1" (the read side), "paint_v1_apply" (H2, sending paint) and
// "paint_v1_keeps_airbrush" (an apply keeps a part's Airbrush spray; the tablet's paint becomes
// touch-ups the PC's next bake keeps - see commit_apply). An app that does not find the last one is
// talking to an older PC that drops the spray, and should say so before the tablet paints such a part.
// "paint_v1_spray" (Airbrush P1, H1): the tablet reads a part's spray field and sends sprayed cells,
// which the PC bakes with its own bake (plan_spray below).
const std::vector<std::string>& pair_features();

// The caps: an object above MAX_TRIANGLES (all its model parts) is listed but cannot be opened;
// MAX_LEAVES is the app's split-tree cap, handed out with the session. MAX_TRIANGLES was S1's 2M; the
// owner raised it to 10M on 2026-11-03, with the app warning before it opens anything over 2M.
constexpr size_t MAX_TRIANGLES = 10000000;
constexpr size_t MAX_LEAVES    = 1000000;
// Open sessions the instance keeps; the oldest is dropped when another one opens.
constexpr size_t MAX_SESSIONS = 16;

// A session id: 16 lowercase hex characters.
bool is_session_id(const std::string& id);
std::string new_session_id();

// The object's key: "o" and its ObjectID, which stays the same through undo / redo and edits for as long as
// the project is open. Indices shift when an object above is deleted; keys do not.
std::string object_key(const ModelObject& object);

// "model_part", "negative_volume", "modifier", "support_blocker", "support_enforcer" or
// "seam_modifier" (the app shows only model parts; the others are listed so it can say why).
std::string volume_type_name(ModelVolumeType type);

struct VolumeSnapshot
{
    size_t                              index { 0 };    // in ModelObject::volumes
    size_t                              id { 0 };       // ObjectID
    std::string                         name;
    ModelVolumeType                     type {};
    std::shared_ptr<const TriangleMesh> mesh;           // shared with the model: read-only, kept alive
    TriangleSelector::TriangleSplittingData paint;      // copied (empty without with_paint)
    bool                                painted { false };
    bool                                airbrushed { false }; // an airbrush field is stored (its bake is in the paint)
    bool                                image_fill { false }; // Image Fill settings are stored
    std::shared_ptr<const Airbrush::AirbrushField> field; // the spray (shared with the model, read-only)
    int                                 extruder { 1 };       // 1-based: the volume's own, else the object's, else 1
    Transform3d                         matrix { Transform3d::Identity() }; // volume in object space
    size_t                              triangles() const;
    size_t                              vertices() const;
    bool                                paintable() const;   // a model part
};

struct ObjectSnapshot
{
    std::string                 key;
    int                         index { -1 }; // in Model::objects now
    std::string                 name;
    int                         plate { -1 }; // the plate of its first instance, -1 on none
    int                         extruder { 1 };  // 1-based; an object without one prints with filament 1
    std::vector<VolumeSnapshot> volumes;
    std::vector<Transform3d>    instances;    // instance matrices (world)
    size_t                      paint_triangles() const; // all model parts
};

// GUI thread (the caller's): cheap - meshes are shared, the paint is copied only with with_paint.
ObjectSnapshot snapshot(const ModelObject& object, int index, int plate, bool with_paint);

struct PaletteSlot
{
    std::string color;  // #RRGGBB, filament_colour
    std::string type;   // filament_type, "" when unknown
    std::string preset; // the slot's filament preset
};

// ---- bodies and hashes (any thread) ----
std::string encode_mesh(const indexed_triangle_set& its);
std::string mesh_hash(const indexed_triangle_set& its);
// The same, remembered per mesh while the model keeps it (a 2M-triangle hash takes ~100 ms).
std::string mesh_hash(const std::shared_ptr<const TriangleMesh>& mesh);
std::string encode_paint(const TriangleMesh& mesh, const TriangleSelector::TriangleSplittingData& paint);
std::string paint_hash(const TriangleSelector::TriangleSplittingData& paint);
std::string palette_hash(const std::vector<PaletteSlot>& palette);
// 16 hex characters over each volume's index, type, mesh hash and paint hash (and, for a part with an
// Airbrush field, its spray_revision), and the palette hash. Changes when anything the app shows
// changes, a PC spray included; transforms are not part of it. A part without a field gives what it
// gave before paint_v1_spray.
std::string revision(const ObjectSnapshot& object, const std::vector<PaletteSlot>& palette);

// ---- apply (H2) ----
// The largest apply body the hub spools (a 2M-triangle object painted all over stays well below).
constexpr size_t MAX_APPLY_BYTES = 256u * 1024 * 1024;
constexpr const char* APPLY_UNDO_LABEL = "Paint from tablet";

struct ApplyVolume
{
    int                        index { -1 };
    uint32_t                   triangles { 0 };
    std::string                mesh_hash;
    std::vector<PaintWireTree> trees;
};

struct ApplyRequest
{
    std::string              revision;
    std::vector<ApplyVolume> volumes;
};

bool        decode_apply(const std::string& body, ApplyRequest& out, std::string& error);
std::string encode_apply(const ApplyRequest& request);

// The paint each model part had when a session last read it, by volume index: what the tablet painted
// on. Kept per revision so a send against an older one can still merge (`plan_apply`).
using PaintByVolume = std::map<int, TriangleSelector::TriangleSplittingData>;
PaintByVolume paint_by_volume(const ObjectSnapshot& object);

// What an apply does, decided before anything changes: the new paint per volume, or the refusal.
struct ApplyPlan
{
    int            status { 200 };
    nlohmann::json answer;  // the refusal's {error, ...}
    std::vector<std::pair<int, TriangleSelector::TriangleSplittingData>> paint; // volume index -> new paint
    size_t         triangles { 0 }; // triangles the tablet sent
};

// The per-triangle merge (owner decision Q4, 2026-11-02): the touched triangles take the tablet's trees,
// every other triangle keeps the PC's current paint. When the PC's paint changed since `request.revision`
// (`base`: the paint at that revision, nullptr when this hub never served it), the send is refused with
// 409 only if a touched triangle is one the PC changed too; the answer lists them. A changed mesh is 409,
// a bad body (tree, triangle, volume, a filament above `filaments`) 400.
ApplyPlan plan_apply(const ApplyRequest& request, const ObjectSnapshot& current, const std::string& current_revision,
                     const PaintByVolume* base, size_t filaments);

// Writes a planned apply (status 200) into `object`: each planned model part takes its merged paint.
// A part's Airbrush field is kept as it is, as the PC's own brush and fill leave it when they paint
// over a spray: the field's bake record holds what its last bake wrote (BakeRecord::baked), so the
// next bake (Airbrush::airbrush_bake with TouchUps) tells the tablet's triangles apart from the spray
// and keeps them as touch-ups. Nothing else in the object changes. The caller takes the undo snapshot
// first. Returns the answer's `volumes`: [{index, airbrush_kept, airbrush_dropped}], where
// airbrush_dropped is always false (kept for apps written against the hub that dropped the spray).
nlohmann::json commit_apply(ModelObject& object, ApplyPlan& plan);

// ---- spray (Airbrush P1, hub half H1; /pair paint_v1_spray) ----
// The tablet sprays with its own field engine on the same grid as the PC's Airbrush field (0.15 mm
// cells in mesh space keyed by integer cell and six-way surface class). The hub hands it the PC's
// field (GET .../spray, "PSF1") and takes back the changed cells with absolute weights (POST
// /r/<token>/i/<pid>/paint/<id>/spray, "PSS1", spooled like apply), merges them into the PC's field
// and bakes them with the PC's own bake on a worker, then commits field and paint as one undo step.
// The wire contract (formats and answers): EdgeSlicer hand-off paint_spray_v1_contract.md.
//
//   spray (application/x-edgeslicer-psspray), little-endian, 104-byte header then 21 bytes per cell:
//     "PSF1"  16 bytes field revision (ASCII hex, all '0' = no field)  float32 cell size
//     3 x float64 origin  uint32 slot count  8 x uint32 slot filament ids (unused 0)
//     float32 grain  uint32 seed  float32 nozzle (0 = Auto)  uint32 mix steps (0 = off)  uint32 cell count
//     per cell: int32 i, j, k  uint8 class  8 x uint8 weights (by slot)
//   sorted ascending by (i, j, k, class), no empty cell.
//
//   spray post (POST .../spray), little-endian:
//     "PSS1"  16 bytes session revision  uint32 L  L bytes of a PSA1 apply body (0 = none)  uint32 volume count
//     per volume: uint32 index  uint32 triangles  64 bytes mesh hash  16 bytes field revision read
//                 float32 cell size  3 x float64 origin  float32 grain  uint32 seed  uint32 slot count
//                 8 x uint32 slot filament ids  uint32 cell count, then cells as above (weights by
//                 this volume's slot list)

constexpr const char* NO_SPRAY_REVISION = "0000000000000000";
constexpr size_t      MAX_SPRAY_BYTES   = MAX_APPLY_BYTES;
constexpr const char* SPRAY_UNDO_LABEL  = "Spray from tablet";
constexpr size_t      SPRAY_HEADER_BYTES        = 104;
constexpr size_t      SPRAY_CELL_BYTES          = 21;
constexpr size_t      SPRAY_VOLUME_HEADER_BYTES = 164;
constexpr uint32_t    SPRAY_MAX_SEED            = 999999;

// The field revision: 16 hex characters over the grid, slots, cells and bake parameters. The second
// form remembers it per field while the model keeps the field (fields are immutable once committed).
std::string spray_revision(const Airbrush::AirbrushField& field);
std::string spray_revision(const std::shared_ptr<const Airbrush::AirbrushField>& field);

// What a part's spray is baked with, as the tablet sees it: grain and seed it may change, nozzle and
// mix steps it may not. A part with a field: what its last bake used; without one: what a new spray on
// the PC would start with (`brush`, the PC's Airbrush tool settings).
struct SpraySettings
{
    float    grain_mm { 1.f };
    uint32_t seed { 0 };
    float    nozzle_mm { 0.f }; // 0 = Auto
    int      mix_steps { 0 };   // 0 = off
};
SpraySettings spray_settings(const Airbrush::AirbrushField* field, const Airbrush::BrushSettings& brush);

struct SprayCell
{
    int32_t                i { 0 }, j { 0 }, k { 0 };
    uint8_t                cls { 0 };
    std::array<uint8_t, 8> w {};
};

// GET .../spray: the part's field (or an empty one, revision NO_SPRAY_REVISION).
struct SprayField
{
    std::string            field_revision { NO_SPRAY_REVISION };
    float                  cell_mm { 0.15f };
    Vec3d                  origin { Vec3d::Zero() };
    std::vector<int>       slots;
    SpraySettings          settings;
    std::vector<SprayCell> cells;
};
std::string encode_spray(const Airbrush::AirbrushField* field, const Airbrush::BrushSettings& brush);
bool        decode_spray(const std::string& body, SprayField& out, std::string& error);

struct SprayVolume
{
    int                    index { -1 };
    uint32_t               triangles { 0 };
    std::string            mesh_hash;
    std::string            field_revision { NO_SPRAY_REVISION };
    float                  cell_mm { 0.15f };
    Vec3d                  origin { Vec3d::Zero() };
    float                  grain_mm { 1.f };
    uint32_t               seed { 0 };
    std::vector<int>       slots;
    std::vector<SprayCell> cells;
};

struct SprayRequest
{
    std::string              revision;
    bool                     has_apply { false };
    ApplyRequest             apply;
    std::vector<SprayVolume> volumes;
};

// Structure only (sizes, counts, classes, weight sums, slot lists, duplicates, grain and seed ranges);
// what needs the PC's state is plan_spray's.
bool        decode_spray_request(const std::string& body, SprayRequest& out, std::string& error);
std::string encode_spray_request(const SprayRequest& request);

// What the plan needs besides the object: taken on the GUI thread with the snapshot.
struct SprayContext
{
    size_t                   filaments { 0 };      // the palette size: filament ids 1..filaments
    Airbrush::BrushSettings  brush;                // the PC's Airbrush tool settings (a new field's bake)
    float                    printer_nozzle { 0.f };   // the selected printer's finest nozzle, 0 unknown
    Airbrush::LadderLookup   ladder;               // the project's mixed filaments (safe on a worker)
};

// One sprayed part, ready to bake on a worker: the merged working field and everything the PC's
// own bake job takes (Airbrush::BakeJob), then its result.
struct SprayJob
{
    int                      index { -1 };
    Airbrush::BakeJob        bake;
    bool                     cells_changed { false };
    Airbrush::BakeJobResult  result;
};

struct SprayPlan
{
    int                   status { 200 };
    nlohmann::json        answer;     // the refusal's {error, code?, ...}
    ApplyPlan             apply;      // the embedded PSA1's paint (empty without one)
    std::vector<SprayJob> jobs;       // sprayed parts that need a bake
    std::string           revision;   // the session revision the plan was made at
};

// Everything checked against `current` (a snapshot with paint) before anything changes: the embedded
// PSA1 (as plan_apply, against `base`), each volume's mesh and field revision (409 spray_changed), the
// filaments (400 for one the project lacks, or a 9th on a part), the grid; then the cells merged by cell
// centre into a copy of each part's field (a new one on a part without) and the bake jobs prepared over
// the paint after the PSA1. Any thread: touches only its arguments.
SprayPlan plan_spray(const SprayRequest& request, const ObjectSnapshot& current, const std::string& current_revision,
                     const PaintByVolume* base, const SprayContext& context);

// The bakes, on the caller's (worker) thread. False with plan.status/answer set when one cannot be made
// (409 spray_needs_pc: an old record whose touch-ups cannot be told apart, or one from another mesh;
// 500 a failed bake).
bool run_spray(SprayPlan& plan);

// Writes a baked plan into `object` (the caller takes the one undo snapshot first and checked that the
// object did not change since the snapshot the plan was made from): each sprayed part's field and baked
// paint, and the PSA1's paint on the parts it touched that were not sprayed. Returns the answer's
// `volumes`.
nlohmann::json commit_spray(ModelObject& object, SprayPlan& plan);

// The cost entry of the answer (null without a result).
nlohmann::json spray_cost_json(const Airbrush::CostJobResult* cost, bool swap_assumed);
// The 200 answer: {ok, revision, undo_label, triangles (the PSA1's), volumes (commit_spray's), cost}.
nlohmann::json spray_answer(const std::string& revision, const std::string& undo_label, size_t triangles, const nlohmann::json& volumes,
                            const nlohmann::json& cost);

// ---- JSON ----
// GET /api/paint/objects: every object with its key, plate, volumes and what opening it costs.
nlohmann::json objects_json(const std::vector<ObjectSnapshot>& objects);
// The paint depth options the PC slices with for this object: definitions (type, label, tooltip,
// unit, limits, enum values) and values (the object's own, else the print preset's).
nlohmann::json paint_depth_json(const DynamicPrintConfig& print, const DynamicPrintConfig& object);
// GET /api/paint/sessions/{id} (and POST /api/paint/sessions).
nlohmann::json session_json(const std::string& id, const std::string& rev, const ObjectSnapshot& object,
                            const std::vector<PaletteSlot>& palette, const nlohmann::json& paint_depth);

} // namespace PaintV1
} // namespace GUI
} // namespace Slic3r
