#include "RemotePaintV1.hpp"

#include "libslic3r/Airbrush/AirbrushBake.hpp"
#include "libslic3r/Airbrush/AirbrushField.hpp"
#include "libslic3r/ImageFill.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <openssl/sha.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <tuple>

namespace Slic3r {
namespace GUI {
namespace PaintV1 {

const std::vector<std::string>& pair_features()
{
    // paint_v1: H1, the read side - objects, sessions, a volume's mesh and the PC's painting;
    // paint_v1_apply: H2, the tablet's paint applied with the per-triangle merge (one undo step);
    // paint_v1_keeps_airbrush: the apply keeps a part's Airbrush spray, and the tablet's paint becomes
    // touch-ups the PC's next bake keeps (commit_apply). Older PCs dropped the spray;
    // paint_v1_spray: Airbrush P1 (H1), GET .../spray and POST .../spray (plan_spray).
    static const std::vector<std::string> f = { "paint_v1", "paint_v1_apply", "paint_v1_keeps_airbrush", "paint_v1_spray" };
    return f;
}

bool is_session_id(const std::string& id)
{
    return id.size() == 16 && id.find_first_not_of("0123456789abcdef") == std::string::npos;
}

std::string new_session_id()
{
    static std::mutex                            mutex;
    static std::mt19937_64                       rng { std::random_device {}() };
    std::lock_guard<std::mutex>                  lock(mutex);
    char                                         buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", (unsigned long long) rng());
    return buf;
}

std::string object_key(const ModelObject& object) { return "o" + std::to_string(object.id().id); }

std::string volume_type_name(ModelVolumeType type)
{
    if (is_precise_seam(type))
        return "seam_modifier";
    switch (type) {
    case ModelVolumeType::MODEL_PART: return "model_part";
    case ModelVolumeType::NEGATIVE_VOLUME: return "negative_volume";
    case ModelVolumeType::PARAMETER_MODIFIER: return "modifier";
    case ModelVolumeType::SUPPORT_BLOCKER: return "support_blocker";
    case ModelVolumeType::SUPPORT_ENFORCER: return "support_enforcer";
    default: return "other";
    }
}

size_t VolumeSnapshot::triangles() const { return mesh ? mesh->its.indices.size() : 0; }
size_t VolumeSnapshot::vertices() const { return mesh ? mesh->its.vertices.size() : 0; }
bool   VolumeSnapshot::paintable() const { return type == ModelVolumeType::MODEL_PART; }

size_t ObjectSnapshot::paint_triangles() const
{
    size_t n = 0;
    for (const VolumeSnapshot& v : volumes)
        if (v.paintable())
            n += v.triangles();
    return n;
}

ObjectSnapshot snapshot(const ModelObject& object, int index, int plate, bool with_paint)
{
    ObjectSnapshot s;
    s.key   = object_key(object);
    s.index = index;
    s.name  = object.name;
    s.plate = plate;
    // 0 = "not set": the PC prints it with filament 1, so the app is told that rather than 0.
    if (const ConfigOption* e = object.config.option("extruder"))
        s.extruder = e->getInt();
    if (s.extruder <= 0)
        s.extruder = 1;
    for (size_t i = 0; i < object.volumes.size(); ++i) {
        const ModelVolume* mv = object.volumes[i];
        VolumeSnapshot     v;
        v.index      = i;
        v.id         = mv->id().id;
        v.name       = mv->name;
        v.type       = mv->type();
        v.mesh       = mv->mesh_ptr();
        v.painted    = mv->is_mm_painted();
        v.airbrushed = mv->airbrush_field != nullptr;
        v.field      = mv->airbrush_field;
        ImageFillParams params;
        v.image_fill = image_fill_params_of(*mv, params);
        v.extruder   = mv->extruder_id() > 0 ? mv->extruder_id() : s.extruder;
        v.matrix     = mv->get_matrix();
        if (with_paint)
            v.paint = mv->mmu_segmentation_facets.get_data();
        s.volumes.push_back(std::move(v));
    }
    for (const ModelInstance* mi : object.instances)
        s.instances.push_back(mi->get_matrix());
    return s;
}

// ---- hashing ----

namespace {

class Sha256
{
public:
    Sha256() { SHA256_Init(&m_ctx); }
    void update(const void* data, size_t len) { SHA256_Update(&m_ctx, data, len); }
    void update(const std::string& s) { update(s.data(), s.size()); }
    std::string hex()
    {
        unsigned char digest[SHA256_DIGEST_LENGTH];
        SHA256_Final(digest, &m_ctx);
        char out[SHA256_DIGEST_LENGTH * 2 + 1];
        for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i)
            std::snprintf(out + 2 * i, 3, "%02x", digest[i]);
        return std::string(out, SHA256_DIGEST_LENGTH * 2);
    }

private:
    SHA256_CTX m_ctx;
};

void put_u32(std::string& out, uint32_t v)
{
    const char b[4] = { char(v & 0xFF), char((v >> 8) & 0xFF), char((v >> 16) & 0xFF), char((v >> 24) & 0xFF) };
    out.append(b, 4);
}

void put_f32(std::string& out, float f)
{
    uint32_t u;
    std::memcpy(&u, &f, 4);
    put_u32(out, u);
}

} // namespace

std::string encode_mesh(const indexed_triangle_set& its)
{
    std::string out;
    out.reserve(12 + its.vertices.size() * 12 + its.indices.size() * 12);
    out.append("PSM1", 4);
    put_u32(out, uint32_t(its.vertices.size()));
    put_u32(out, uint32_t(its.indices.size()));
    for (const Vec3f& v : its.vertices)
        for (int i = 0; i < 3; ++i)
            put_f32(out, v[i]);
    for (const stl_triangle_vertex_indices& f : its.indices)
        for (int i = 0; i < 3; ++i)
            put_u32(out, uint32_t(f[i]));
    return out;
}

std::string mesh_hash(const indexed_triangle_set& its)
{
    // The body after the header, in slices, so a 2M-triangle mesh is not encoded twice in memory.
    Sha256      sha;
    std::string chunk;
    chunk.reserve(1 << 16);
    auto flush = [&](bool force) {
        if (force || chunk.size() >= (1 << 16) - 12) {
            sha.update(chunk);
            chunk.clear();
        }
    };
    for (const Vec3f& v : its.vertices) {
        for (int i = 0; i < 3; ++i)
            put_f32(chunk, v[i]);
        flush(false);
    }
    for (const stl_triangle_vertex_indices& f : its.indices) {
        for (int i = 0; i < 3; ++i)
            put_u32(chunk, uint32_t(f[i]));
        flush(false);
    }
    flush(true);
    return sha.hex();
}

std::string mesh_hash(const std::shared_ptr<const TriangleMesh>& mesh)
{
    if (!mesh)
        return mesh_hash(indexed_triangle_set());
    // A model's meshes are immutable and shared: an edit replaces the pointer. The weak_ptr tells a
    // freed mesh from a new one that happens to get the same address.
    struct Entry
    {
        std::weak_ptr<const TriangleMesh> mesh;
        std::string                       hash;
    };
    static std::mutex                                   mutex;
    static std::map<const TriangleMesh*, Entry>         cache;
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto                        it = cache.find(mesh.get());
        if (it != cache.end() && !it->second.mesh.expired() && it->second.mesh.lock() == mesh)
            return it->second.hash;
    }
    std::string h = mesh_hash(mesh->its);
    std::lock_guard<std::mutex> lock(mutex);
    for (auto it = cache.begin(); it != cache.end();)
        it = it->second.mesh.expired() ? cache.erase(it) : std::next(it);
    cache[mesh.get()] = Entry { mesh, h };
    return h;
}

std::string encode_paint(const TriangleMesh& mesh, const TriangleSelector::TriangleSplittingData& paint)
{
    std::string out("PSP1", 4);
    put_u32(out, 0); // the state count, patched below
    uint32_t states = 0;
    if (!paint.triangles_to_split.empty()) {
        TriangleSelector selector(mesh);
        selector.deserialize(paint);
        for (size_t s = 1; s < paint.used_states.size(); ++s) {
            if (!paint.used_states[s])
                continue;
            std::vector<int>           source;
            const indexed_triangle_set its = selector.get_facets_strict(EnforcerBlockerType(s), &source);
            if (its.indices.empty())
                continue;
            put_u32(out, uint32_t(s));
            put_u32(out, uint32_t(its.indices.size()));
            for (const stl_triangle_vertex_indices& f : its.indices)
                for (int c = 0; c < 3; ++c)
                    for (int i = 0; i < 3; ++i)
                        put_f32(out, its.vertices[size_t(f[c])][i]);
            for (size_t t = 0; t < its.indices.size(); ++t)
                put_u32(out, uint32_t(t < source.size() ? source[t] : -1));
            ++states;
        }
    }
    std::string count;
    put_u32(count, states);
    out.replace(4, 4, count);
    return out;
}

std::string paint_hash(const TriangleSelector::TriangleSplittingData& paint)
{
    Sha256      sha;
    std::string buf;
    put_u32(buf, uint32_t(paint.triangles_to_split.size()));
    for (const TriangleSelector::TriangleBitStreamMapping& m : paint.triangles_to_split) {
        put_u32(buf, uint32_t(m.triangle_idx));
        put_u32(buf, uint32_t(m.bitstream_start_idx));
    }
    put_u32(buf, uint32_t(paint.bitstream.size()));
    uint8_t byte = 0;
    for (size_t i = 0; i < paint.bitstream.size(); ++i) {
        if (paint.bitstream[i])
            byte |= uint8_t(1u << (i % 8));
        if (i % 8 == 7) {
            buf.push_back(char(byte));
            byte = 0;
        }
    }
    if (paint.bitstream.size() % 8 != 0)
        buf.push_back(char(byte));
    sha.update(buf);
    return sha.hex();
}

std::string palette_hash(const std::vector<PaletteSlot>& palette)
{
    Sha256 sha;
    for (const PaletteSlot& p : palette)
        sha.update(p.color + "\t" + p.type + "\t" + p.preset + "\n");
    return sha.hex();
}

std::string revision(const ObjectSnapshot& object, const std::vector<PaletteSlot>& palette)
{
    Sha256 sha;
    // The session is bound to one object already: its volumes by index and type, not their ObjectIDs,
    // so the same project gives the same revision on every run (and in the fixtures).
    sha.update("paint_v1\n");
    // A part with an Airbrush field adds its spray revision (paint_v1_spray), so a PC spray moves the
    // revision even where it leaves the paint as it was; a part without one hashes as before.
    for (const VolumeSnapshot& v : object.volumes)
        sha.update("v " + std::to_string(v.index) + " " + volume_type_name(v.type) + " " + mesh_hash(v.mesh) + " " +
                   paint_hash(v.paint) + (v.field ? " f " + spray_revision(v.field) : std::string()) + "\n");
    sha.update("p " + palette_hash(palette) + "\n");
    return sha.hex().substr(0, 16);
}

// ---- apply (H2) ----

namespace {

struct Reader
{
    const std::string& b;
    size_t             at { 0 };
    bool               ok { true };

    uint32_t u32()
    {
        if (at + 4 > b.size()) { ok = false; return 0; }
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i)
            v |= uint32_t(uint8_t(b[at + i])) << (8 * i);
        at += 4;
        return v;
    }

    std::string text(size_t n)
    {
        if (at + n > b.size()) { ok = false; return {}; }
        std::string out = b.substr(at, n);
        at += n;
        return out;
    }
};

bool is_hex(const std::string& s) { return s.find_first_not_of("0123456789abcdef") == std::string::npos; }

} // namespace

bool decode_apply(const std::string& body, ApplyRequest& out, std::string& error)
{
    out = ApplyRequest();
    Reader r { body };
    if (r.text(4) != "PSA1") { error = "not a paint apply body"; return false; }
    out.revision = r.text(16);
    const uint32_t n_volumes = r.u32();
    if (!r.ok || !is_hex(out.revision)) { error = "the body is truncated or its revision is not hex"; return false; }
    // Every volume and tree costs at least 8 bytes: a count past that is a lie, refused before allocating.
    if (n_volumes > body.size() / 8) { error = "the body is truncated"; return false; }
    std::set<int> seen;
    for (uint32_t v = 0; v < n_volumes; ++v) {
        ApplyVolume vol;
        vol.index     = int(r.u32());
        vol.triangles = r.u32();
        vol.mesh_hash = r.text(64);
        const uint32_t n_trees = r.u32();
        if (!r.ok || n_trees > body.size() / 8 || !is_hex(vol.mesh_hash)) { error = "the body is truncated"; return false; }
        if (!seen.insert(vol.index).second) { error = "volume " + std::to_string(vol.index) + " is listed twice"; return false; }
        vol.trees.reserve(n_trees);
        for (uint32_t t = 0; t < n_trees; ++t) {
            const uint32_t tri = r.u32(), n = r.u32();
            if (!r.ok || n == 0 || r.at + n > body.size()) { error = "the body is truncated"; return false; }
            vol.trees.emplace_back(int(tri), std::vector<uint8_t>(body.begin() + r.at, body.begin() + r.at + n));
            r.at += n;
        }
        out.volumes.push_back(std::move(vol));
    }
    if (r.at != body.size()) { error = "the body has trailing bytes"; return false; }
    return true;
}

std::string encode_apply(const ApplyRequest& request)
{
    std::string out("PSA1", 4);
    std::string rev = request.revision;
    rev.resize(16, '0');
    out += rev;
    put_u32(out, uint32_t(request.volumes.size()));
    for (const ApplyVolume& v : request.volumes) {
        put_u32(out, uint32_t(v.index));
        put_u32(out, v.triangles);
        std::string hash = v.mesh_hash;
        hash.resize(64, '0');
        out += hash;
        put_u32(out, uint32_t(v.trees.size()));
        for (const PaintWireTree& t : v.trees) {
            put_u32(out, uint32_t(t.first));
            put_u32(out, uint32_t(t.second.size()));
            out.append(reinterpret_cast<const char*>(t.second.data()), t.second.size());
        }
    }
    return out;
}

PaintByVolume paint_by_volume(const ObjectSnapshot& object)
{
    PaintByVolume out;
    for (const VolumeSnapshot& v : object.volumes)
        if (v.paintable())
            out[int(v.index)] = v.paint;
    return out;
}

ApplyPlan plan_apply(const ApplyRequest& request, const ObjectSnapshot& current, const std::string& current_revision,
                     const PaintByVolume* base, size_t filaments)
{
    ApplyPlan plan;
    auto refuse = [&plan](int status, nlohmann::json answer) {
        plan.status = status;
        plan.answer = std::move(answer);
        plan.paint.clear();
        return plan;
    };
    if (request.volumes.empty())
        return refuse(400, { { "error", "nothing to apply" } });
    const bool    moved = request.revision != current_revision;
    nlohmann::json conflicts = nlohmann::json::array();
    for (const ApplyVolume& want : request.volumes) {
        const VolumeSnapshot* vol = nullptr;
        for (const VolumeSnapshot& v : current.volumes)
            if (int(v.index) == want.index && v.paintable())
                vol = &v;
        if (vol == nullptr || !vol->mesh)
            return refuse(400, { { "error", "no such volume (" + std::to_string(want.index) + " is not a model part)" } });
        if (want.triangles != vol->triangles() || want.mesh_hash != mesh_hash(vol->mesh))
            return refuse(409, { { "error", "the mesh changed on the PC" }, { "revision", current_revision }, { "volume", want.index } });
        std::string error;
        for (const PaintWireTree& t : want.trees)
            if (!paint_wire_check_tree(t.second, error))
                return refuse(400, { { "error", "volume " + std::to_string(want.index) + ", triangle " + std::to_string(t.first) + ": " + error } });
        const int top = paint_wire_max_state(want.trees, error);
        if (top < 0)
            return refuse(400, { { "error", error } });
        if (size_t(top) > filaments)
            return refuse(400, { { "error", "filament " + std::to_string(top) + " is not in the project (it has " +
                                            std::to_string(filaments) + ")" } });
        if (moved) {
            if (base == nullptr || base->count(want.index) == 0)
                return refuse(409, { { "error", "the PC's paint changed; read the object again" }, { "revision", current_revision } });
            const TriangleSelector::TriangleSplittingData& then = base->at(want.index);
            nlohmann::json clash = nlohmann::json::array();
            for (const PaintWireTree& t : want.trees)
                if (paint_wire_triangle_bits(then, t.first) != paint_wire_triangle_bits(vol->paint, t.first))
                    clash.push_back(t.first);
            if (!clash.empty())
                conflicts.push_back({ { "volume", want.index }, { "triangles", clash } });
        }
        TriangleSelector::TriangleSplittingData merged;
        if (!paint_wire_apply(vol->triangles(), want.trees, vol->paint, merged, error))
            return refuse(400, { { "error", "volume " + std::to_string(want.index) + ": " + error } });
        plan.paint.emplace_back(want.index, std::move(merged));
        plan.triangles += want.trees.size();
    }
    if (!conflicts.empty())
        return refuse(409, { { "error", "the PC painted some of the same triangles" }, { "revision", current_revision },
                             { "conflicts", conflicts } });
    return plan;
}

nlohmann::json commit_apply(ModelObject& object, ApplyPlan& plan)
{
    nlohmann::json volumes = nlohmann::json::array();
    for (auto& [vi, paint] : plan.paint) {
        if (vi < 0 || size_t(vi) >= object.volumes.size() || !object.volumes[size_t(vi)]->is_model_part())
            continue; // plan_apply only plans model parts; never write anything else
        ModelVolume* mv = object.volumes[size_t(vi)];
        mv->mmu_segmentation_facets.set_data(std::move(paint));
        // The field stays (Airbrush P0): see the header. Like GLGizmoMmuSegmentation::update_model_object,
        // only the paint is written.
        volumes.push_back({ { "index", vi }, { "airbrush_kept", mv->airbrush_field != nullptr }, { "airbrush_dropped", false } });
    }
    plan.paint.clear();
    return volumes;
}

// ---- spray (Airbrush P1, hub half H1) ----
namespace {

namespace AB = Slic3r::Airbrush;

static_assert(AB::AIRBRUSH_MAX_SLOTS == 8, "the spray bodies carry 8 weights per cell");

// The PC's cell keys hold 20-bit signed cell coordinates.
constexpr int64_t SPRAY_CELL_MIN = -(int64_t(1) << 19);
constexpr int64_t SPRAY_CELL_MAX = (int64_t(1) << 19) - 1;

void put_f64(std::string& out, double d)
{
    uint64_t u;
    std::memcpy(&u, &d, 8);
    put_u32(out, uint32_t(u & 0xFFFFFFFFu));
    put_u32(out, uint32_t(u >> 32));
}

void put_i32(std::string& out, int32_t v) { put_u32(out, uint32_t(v)); }

float read_f32(Reader& r)
{
    const uint32_t u = r.u32();
    float          f;
    std::memcpy(&f, &u, 4);
    return f;
}

double read_f64(Reader& r)
{
    const uint64_t lo = r.u32(), hi = r.u32();
    const uint64_t u  = lo | (hi << 32);
    double         d;
    std::memcpy(&d, &u, 8);
    return d;
}

uint8_t read_u8(Reader& r)
{
    if (r.at + 1 > r.b.size()) { r.ok = false; return 0; }
    return uint8_t(r.b[r.at++]);
}

void put_cell(std::string& out, const SprayCell& c)
{
    put_i32(out, c.i);
    put_i32(out, c.j);
    put_i32(out, c.k);
    out.push_back(char(c.cls));
    out.append(reinterpret_cast<const char*>(c.w.data()), 8);
}

SprayCell read_cell(Reader& r)
{
    SprayCell c;
    c.i   = int32_t(r.u32());
    c.j   = int32_t(r.u32());
    c.k   = int32_t(r.u32());
    c.cls = read_u8(r);
    for (uint8_t& w : c.w)
        w = read_u8(r);
    return c;
}

bool cell_less(const SprayCell& a, const SprayCell& b)
{
    return std::tie(a.i, a.j, a.k, a.cls) < std::tie(b.i, b.j, b.k, b.cls);
}

bool cell_same_key(const SprayCell& a, const SprayCell& b) { return a.i == b.i && a.j == b.j && a.k == b.k && a.cls == b.cls; }

// The field's cells in wire order: sorted by (i, j, k, class), empty cells left out.
std::vector<SprayCell> sorted_cells(const AB::AirbrushField& field)
{
    std::vector<SprayCell> out;
    out.reserve(field.size());
    for (const auto& [key, cell] : field.cells()) {
        if (cell.empty())
            continue;
        int64_t   i, j, k;
        int       cls;
        AB::AirbrushField::split_key(key, i, j, k, cls);
        SprayCell c;
        c.i   = int32_t(i);
        c.j   = int32_t(j);
        c.k   = int32_t(k);
        c.cls = uint8_t(cls);
        std::copy(cell.w.begin(), cell.w.end(), c.w.begin());
        out.push_back(c);
    }
    std::sort(out.begin(), out.end(), cell_less);
    return out;
}

bool finite3(const Vec3d& v) { return std::isfinite(v.x()) && std::isfinite(v.y()) && std::isfinite(v.z()); }

// The desktop's wording for a 9th filament on a part (GLGizmoMmuSegmentation, the Airbrush stroke).
std::string too_many_filaments_message()
{
    return "The airbrush sprays at most " + std::to_string(AB::AIRBRUSH_MAX_SLOTS) +
           " different filaments per part. Erase one of them first, or pick a filament this part already uses.";
}

// The print scale a part is baked at, from the snapshot (instance 0 x volume, as airbrush_print_scale),
// exactly 1 for an unscaled part (as the gizmo's print_scale_of).
float snapshot_print_scale(const ObjectSnapshot& object, const VolumeSnapshot& v)
{
    Transform3d t = v.matrix;
    if (!object.instances.empty())
        t = object.instances.front() * t;
    const double det = std::abs(t.linear().determinant());
    const float  s   = det > 0. ? float(std::cbrt(det)) : 1.f;
    return std::abs(s - 1.f) < 1e-5f ? 1.f : s;
}

} // namespace

std::string spray_revision(const AB::AirbrushField& field)
{
    Sha256      sha;
    std::string buf("PSF1 revision\n");
    put_f32(buf, field.cell_size());
    put_f64(buf, field.origin().x());
    put_f64(buf, field.origin().y());
    put_f64(buf, field.origin().z());
    put_u32(buf, uint32_t(field.slots().size()));
    for (int s : field.slots())
        put_u32(buf, uint32_t(s));
    put_u32(buf, uint32_t(field.bake_params().size()));
    buf += field.bake_params();
    sha.update(buf);
    buf.clear();
    const std::vector<SprayCell> cells = sorted_cells(field);
    std::string                  count;
    put_u32(count, uint32_t(cells.size()));
    sha.update(count);
    for (const SprayCell& c : cells) {
        put_cell(buf, c);
        if (buf.size() >= (1 << 16)) {
            sha.update(buf);
            buf.clear();
        }
    }
    sha.update(buf);
    std::string rev = sha.hex().substr(0, 16);
    if (rev == NO_SPRAY_REVISION)
        rev[15] = '1'; // never the "no field" revision
    return rev;
}

std::string spray_revision(const std::shared_ptr<const AB::AirbrushField>& field)
{
    if (!field)
        return NO_SPRAY_REVISION;
    // As mesh_hash: a committed field is never changed in place (an edit commits a new pointer), and the
    // weak_ptr tells a freed field from a new one at the same address.
    struct Entry
    {
        std::weak_ptr<const AB::AirbrushField> field;
        std::string                            rev;
    };
    static std::mutex                                mutex;
    static std::map<const AB::AirbrushField*, Entry> cache;
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto                        it = cache.find(field.get());
        if (it != cache.end() && !it->second.field.expired() && it->second.field.lock() == field)
            return it->second.rev;
    }
    std::string rev = spray_revision(*field);
    std::lock_guard<std::mutex> lock(mutex);
    for (auto it = cache.begin(); it != cache.end();)
        it = it->second.field.expired() ? cache.erase(it) : std::next(it);
    cache[field.get()] = Entry { field, rev };
    return rev;
}

SpraySettings spray_settings(const AB::AirbrushField* field, const AB::BrushSettings& brush_in)
{
    SpraySettings          s;
    AB::AirbrushBakeParams p;
    if (field != nullptr && AB::AirbrushBakeParams::from_string(field->bake_params(), p)) {
        s.grain_mm  = p.grain_mm;
        s.seed      = p.seed;
        s.nozzle_mm = p.design_nozzle_mm;
        s.mix_steps = std::max(p.mix_steps, 0);
        return s;
    }
    AB::BrushSettings brush = brush_in;
    brush.sanitize();
    s.grain_mm  = brush.grain_mm;
    s.seed      = brush.seed;
    s.nozzle_mm = brush.nozzle_mm;
    s.mix_steps = brush.mix_steps ? AB::AIRBRUSH_DEFAULT_MIX_STEPS : 0;
    return s;
}

std::string encode_spray(const AB::AirbrushField* field, const AB::BrushSettings& brush)
{
    std::string out("PSF1", 4);
    const std::vector<SprayCell> cells = field ? sorted_cells(*field) : std::vector<SprayCell>();
    out += field ? spray_revision(*field) : std::string(NO_SPRAY_REVISION);
    put_f32(out, field ? field->cell_size() : AB::AIRBRUSH_CELL_MM);
    const Vec3d origin = field ? field->origin() : Vec3d::Zero();
    put_f64(out, origin.x());
    put_f64(out, origin.y());
    put_f64(out, origin.z());
    const std::vector<int> slots = field ? field->slots() : std::vector<int>();
    put_u32(out, uint32_t(slots.size()));
    for (size_t s = 0; s < 8; ++s)
        put_u32(out, s < slots.size() ? uint32_t(slots[s]) : 0u);
    const SpraySettings st = spray_settings(field, brush);
    put_f32(out, st.grain_mm);
    put_u32(out, st.seed);
    put_f32(out, st.nozzle_mm);
    put_u32(out, uint32_t(st.mix_steps));
    put_u32(out, uint32_t(cells.size()));
    out.reserve(out.size() + cells.size() * SPRAY_CELL_BYTES);
    for (const SprayCell& c : cells)
        put_cell(out, c);
    return out;
}

bool decode_spray(const std::string& body, SprayField& out, std::string& error)
{
    out = SprayField();
    Reader r { body };
    if (r.text(4) != "PSF1") { error = "not a spray body"; return false; }
    out.field_revision = r.text(16);
    out.cell_mm        = read_f32(r);
    out.origin.x()     = read_f64(r);
    out.origin.y()     = read_f64(r);
    out.origin.z()     = read_f64(r);
    const uint32_t n   = r.u32();
    std::array<uint32_t, 8> slots {};
    for (uint32_t& s : slots)
        s = r.u32();
    out.settings.grain_mm  = read_f32(r);
    out.settings.seed      = r.u32();
    out.settings.nozzle_mm = read_f32(r);
    out.settings.mix_steps = int(r.u32());
    const uint32_t m       = r.u32();
    if (!r.ok || n > 8 || !is_hex(out.field_revision)) { error = "the spray header is damaged"; return false; }
    if (body.size() != SPRAY_HEADER_BYTES + size_t(m) * SPRAY_CELL_BYTES) { error = "the spray body has the wrong size"; return false; }
    for (uint32_t s = 0; s < n; ++s)
        out.slots.push_back(int(slots[s]));
    out.cells.reserve(m);
    for (uint32_t c = 0; c < m; ++c)
        out.cells.push_back(read_cell(r));
    return r.ok;
}

bool decode_spray_request(const std::string& body, SprayRequest& out, std::string& error)
{
    out = SprayRequest();
    Reader r { body };
    if (r.text(4) != "PSS1") { error = "not a spray body"; return false; }
    out.revision     = r.text(16);
    const uint32_t L = r.u32();
    if (!r.ok || !is_hex(out.revision)) { error = "the body is truncated or its revision is not hex"; return false; }
    if (L > body.size() - r.at) { error = "the body is truncated"; return false; }
    if (L > 0) {
        if (!decode_apply(body.substr(r.at, L), out.apply, error)) { error = "the paint diff: " + error; return false; }
        out.has_apply = true;
        r.at += L;
    }
    const uint32_t V = r.u32();
    if (!r.ok || V > (body.size() - r.at) / SPRAY_VOLUME_HEADER_BYTES) { error = "the body is truncated"; return false; }
    std::set<int> seen;
    for (uint32_t vi = 0; vi < V; ++vi) {
        SprayVolume v;
        v.index          = int(r.u32());
        v.triangles      = r.u32();
        v.mesh_hash      = r.text(64);
        v.field_revision = r.text(16);
        v.cell_mm        = read_f32(r);
        v.origin.x()     = read_f64(r);
        v.origin.y()     = read_f64(r);
        v.origin.z()     = read_f64(r);
        v.grain_mm       = read_f32(r);
        v.seed           = r.u32();
        const uint32_t n = r.u32();
        std::array<uint32_t, 8> slots {};
        for (uint32_t& s : slots)
            s = r.u32();
        const uint32_t m = r.u32();
        const std::string where = "volume " + std::to_string(v.index) + ": ";
        if (!r.ok || !is_hex(v.mesh_hash) || !is_hex(v.field_revision)) { error = "the body is truncated"; return false; }
        if (m > (body.size() - r.at) / SPRAY_CELL_BYTES) { error = "the body is truncated"; return false; }
        if (!seen.insert(v.index).second) { error = "volume " + std::to_string(v.index) + " is listed twice"; return false; }
        if (!(v.cell_mm > 0.f) || !std::isfinite(v.cell_mm) || !finite3(v.origin)) { error = where + "the grid is not a number"; return false; }
        if (!std::isfinite(v.grain_mm) || v.grain_mm < AB::AIRBRUSH_MIN_GRAIN_MM - 1e-4f || v.grain_mm > AB::AIRBRUSH_GRAIN_MAX + 1e-4f) {
            error = where + "the grain must be 0.1 to 3 mm";
            return false;
        }
        if (v.seed > SPRAY_MAX_SEED) { error = where + "the seed must be 0 to " + std::to_string(SPRAY_MAX_SEED); return false; }
        if (n > 8) { error = where + "at most 8 slots"; return false; }
        for (uint32_t s = 0; s < 8; ++s) {
            if (s >= n) {
                if (slots[s] != 0) { error = where + "an unused slot is not 0"; return false; }
                continue;
            }
            if (slots[s] == 0 || slots[s] > uint32_t(EnforcerBlockerType::ExtruderMax)) { error = where + "slot " + std::to_string(s) + " is not a filament"; return false; }
            for (uint32_t t = 0; t < s; ++t)
                if (slots[t] == slots[s]) { error = where + "filament " + std::to_string(slots[s]) + " is listed twice"; return false; }
            v.slots.push_back(int(slots[s]));
        }
        v.cells.reserve(m);
        for (uint32_t c = 0; c < m; ++c) {
            SprayCell cell = read_cell(r);
            if (cell.cls > 5) { error = where + "a cell's surface class is not 0-5"; return false; }
            uint32_t sum = 0;
            for (size_t s = 0; s < 8; ++s) {
                if (s >= n && cell.w[s] != 0) { error = where + "a cell has weight on an unused slot"; return false; }
                sum += cell.w[s];
            }
            if (sum > 255) { error = where + "a cell's weights add up to more than 255"; return false; }
            v.cells.push_back(cell);
        }
        if (!r.ok) { error = "the body is truncated"; return false; }
        std::vector<SprayCell> keys = v.cells;
        std::sort(keys.begin(), keys.end(), cell_less);
        if (std::adjacent_find(keys.begin(), keys.end(), cell_same_key) != keys.end()) { error = where + "a cell is listed twice"; return false; }
        out.volumes.push_back(std::move(v));
    }
    if (r.at != body.size()) { error = "the body has trailing bytes"; return false; }
    if (out.volumes.empty() && !out.has_apply) { error = "nothing to spray"; return false; }
    return true;
}

std::string encode_spray_request(const SprayRequest& request)
{
    std::string out("PSS1", 4);
    std::string rev = request.revision;
    rev.resize(16, '0');
    out += rev;
    const std::string apply = request.has_apply ? encode_apply(request.apply) : std::string();
    put_u32(out, uint32_t(apply.size()));
    out += apply;
    put_u32(out, uint32_t(request.volumes.size()));
    for (const SprayVolume& v : request.volumes) {
        put_u32(out, uint32_t(v.index));
        put_u32(out, v.triangles);
        std::string hash = v.mesh_hash;
        hash.resize(64, '0');
        out += hash;
        std::string frev = v.field_revision;
        frev.resize(16, '0');
        out += frev;
        put_f32(out, v.cell_mm);
        put_f64(out, v.origin.x());
        put_f64(out, v.origin.y());
        put_f64(out, v.origin.z());
        put_f32(out, v.grain_mm);
        put_u32(out, v.seed);
        put_u32(out, uint32_t(v.slots.size()));
        for (size_t s = 0; s < 8; ++s)
            put_u32(out, s < v.slots.size() ? uint32_t(v.slots[s]) : 0u);
        put_u32(out, uint32_t(v.cells.size()));
        for (const SprayCell& c : v.cells)
            put_cell(out, c);
    }
    return out;
}

SprayPlan plan_spray(const SprayRequest& request, const ObjectSnapshot& current, const std::string& current_revision,
                     const PaintByVolume* base, const SprayContext& context)
{
    SprayPlan plan;
    plan.revision = current_revision;
    auto refuse = [&plan](int status, nlohmann::json answer) {
        plan.status = status;
        plan.answer = std::move(answer);
        plan.jobs.clear();
        plan.apply = ApplyPlan();
        return std::move(plan);
    };

    // The tablet's brush and fill edits go first, checked exactly as an apply.
    std::map<int, const TriangleSelector::TriangleSplittingData*> painted;
    if (request.has_apply) {
        plan.apply = plan_apply(request.apply, current, current_revision, base, context.filaments);
        if (plan.apply.status != 200) {
            nlohmann::json answer = plan.apply.answer;
            if (plan.apply.status == 409) {
                if (answer.contains("conflicts"))
                    answer["code"] = "paint_conflict";
                else if (answer.contains("volume"))
                    answer["code"] = "mesh_changed";
                else
                    answer["code"] = "paint_changed";
                answer["revision"] = current_revision;
            }
            return refuse(plan.apply.status, std::move(answer));
        }
        for (const auto& [vi, paint] : plan.apply.paint)
            painted[vi] = &paint;
    }

    for (const SprayVolume& want : request.volumes) {
        const VolumeSnapshot* vol = nullptr;
        for (const VolumeSnapshot& v : current.volumes)
            if (int(v.index) == want.index && v.paintable())
                vol = &v;
        if (vol == nullptr || !vol->mesh)
            return refuse(400, { { "error", "no such volume (" + std::to_string(want.index) + " is not a model part)" } });
        if (want.triangles != vol->triangles() || want.mesh_hash != mesh_hash(vol->mesh))
            return refuse(409, { { "error", "the mesh changed on the PC" }, { "code", "mesh_changed" }, { "revision", current_revision },
                                 { "volume", want.index } });
        const std::string now = spray_revision(vol->field);
        if (want.field_revision != now)
            return refuse(409, { { "error", "the PC's spray on this part changed; read it again" }, { "code", "spray_changed" },
                                 { "revision", current_revision }, { "volume", want.index }, { "field_revision", now } });
        const float cell_mm = vol->field ? vol->field->cell_size() : AB::AIRBRUSH_CELL_MM;
        if (std::abs(double(want.cell_mm) - double(cell_mm)) > 1e-6)
            return refuse(400, { { "error", "volume " + std::to_string(want.index) + ": the grid's cell size is not the PC's" } });

        // The tablet's slots that carry weight somewhere; a slot whose cells all erase needs no slot here.
        std::array<bool, 8> used {};
        for (const SprayCell& c : want.cells)
            for (size_t s = 0; s < want.slots.size(); ++s)
                used[s] = used[s] || c.w[s] != 0;
        for (size_t s = 0; s < want.slots.size(); ++s)
            if (used[s] && size_t(want.slots[s]) > context.filaments)
                return refuse(400, { { "error", "filament " + std::to_string(want.slots[s]) + " is not in the project (it has " +
                                                    std::to_string(context.filaments) + ")" } });

        const SpraySettings before   = spray_settings(vol->field.get(), context.brush);
        const bool          settings = std::abs(want.grain_mm - before.grain_mm) > 1e-4f || want.seed != before.seed;
        if (want.cells.empty() && (!vol->field || !settings))
            continue; // nothing to do on this part

        auto field = vol->field ? std::make_shared<AB::AirbrushField>(*vol->field) : std::make_shared<AB::AirbrushField>();
        std::array<int, 8> slot_map;
        slot_map.fill(-1);
        for (size_t s = 0; s < want.slots.size(); ++s) {
            if (!used[s])
                continue;
            slot_map[s] = field->add_slot(want.slots[s]);
            if (slot_map[s] < 0)
                return refuse(400, { { "error", too_many_filaments_message() }, { "code", "too_many_filaments" }, { "volume", want.index } });
        }

        // By cell centre: the tablet's cell on its own grid, then the PC cell that centre falls in.
        const double h_tab = double(want.cell_mm);
        const double h_pc  = double(field->cell_size());
        for (const SprayCell& c : want.cells) {
            const Vec3d centre = want.origin + Vec3d((double(c.i) + 0.5) * h_tab, (double(c.j) + 0.5) * h_tab, (double(c.k) + 0.5) * h_tab);
            const Vec3d q      = (centre - field->origin()) / h_pc;
            const double fi = std::floor(q.x()), fj = std::floor(q.y()), fk = std::floor(q.z());
            if (!(fi >= double(SPRAY_CELL_MIN) && fi <= double(SPRAY_CELL_MAX) && fj >= double(SPRAY_CELL_MIN) &&
                  fj <= double(SPRAY_CELL_MAX) && fk >= double(SPRAY_CELL_MIN) && fk <= double(SPRAY_CELL_MAX)))
                return refuse(400, { { "error", "volume " + std::to_string(want.index) + ": a cell is outside the PC's grid" } });
            AB::Weights w {};
            for (size_t s = 0; s < want.slots.size(); ++s)
                if (c.w[s] != 0)
                    w[size_t(slot_map[s])] = c.w[s];
            field->set_cell(AB::AirbrushField::make_key(int64_t(fi), int64_t(fj), int64_t(fk), int(c.cls)), w);
        }

        // The bake parameters as the PC's own bake job takes them (GLGizmoMmuSegmentation::airbrush_start_bake),
        // with the tablet's grain and seed.
        const int              base_filament = std::max(vol->extruder, 1);
        AB::AirbrushBakeParams params;
        if (!(vol->field && AB::AirbrushBakeParams::from_string(vol->field->bake_params(), params)))
            params = AB::bake_params_from(context.brush, base_filament, context.printer_nozzle);
        params.grain_mm      = want.grain_mm;
        params.seed          = want.seed;
        params.base_filament = base_filament;
        AB::airbrush_apply_nozzle_floors(params, AB::airbrush_design_nozzle(params, context.printer_nozzle));
        params.print_scale   = snapshot_print_scale(current, *vol);

        SprayJob job;
        job.index              = want.index;
        job.cells_changed      = !want.cells.empty();
        job.bake.mesh          = vol->mesh;
        job.bake.field         = field;
        auto it                = painted.find(want.index);
        job.bake.current       = it != painted.end() ? *it->second : vol->paint;
        job.bake.params        = params;
        if (params.mix_steps >= 2)
            job.bake.ladder = context.ladder;
        job.bake.overwrite     = false;
        job.bake.committed     = vol->field;
        job.bake.new_strokes   = job.cells_changed;
        plan.jobs.push_back(std::move(job));
    }
    return plan;
}

bool run_spray(SprayPlan& plan)
{
    for (SprayJob& job : plan.jobs) {
        job.result = AB::run_bake_job(job.bake);
        switch (job.result.status) {
        case AB::BakeJobResult::Status::Ok:
            // Warm the revision cache on this thread: commit_spray puts this very field on the part.
            if (job.result.field)
                spray_revision(std::shared_ptr<const AB::AirbrushField>(job.result.field));
            break;
        case AB::BakeJobResult::Status::ForeignEdit:
        case AB::BakeJobResult::Status::StaleRecord:
            plan.status = 409;
            plan.answer = { { "error", "the PC must re-spray this part first: open the Airbrush tool on the PC and choose Reset to spray "
                                       "or Discard spray, then send again" },
                            { "code", "spray_needs_pc" }, { "revision", plan.revision }, { "volume", job.index } };
            plan.jobs.clear();
            return false;
        case AB::BakeJobResult::Status::Failed:
        default:
            plan.status = 500;
            plan.answer = { { "error", "the bake failed: " + job.result.error }, { "volume", job.index } };
            plan.jobs.clear();
            return false;
        }
    }
    return true;
}

nlohmann::json commit_spray(ModelObject& object, SprayPlan& plan)
{
    nlohmann::json volumes = nlohmann::json::array();
    std::set<int>  sprayed;
    for (SprayJob& job : plan.jobs) {
        const int vi = job.index;
        if (vi < 0 || size_t(vi) >= object.volumes.size() || !object.volumes[size_t(vi)]->is_model_part() ||
            job.result.status != AB::BakeJobResult::Status::Ok)
            continue; // plan_spray only plans model parts; never write anything else
        ModelVolume* mv = object.volumes[size_t(vi)];
        // The field and the paint baked from it, together (the PC's own commit, Airbrush::commit_bake). The
        // bake ran over the paint after the PSA1, so it carries the tablet's brush edits as touch-ups.
        AB::commit_bake(*mv, job.result);
        sprayed.insert(vi);
        const AB::AirbrushBakeStats& st = job.result.stats;
        nlohmann::json slots = nlohmann::json::array();
        if (mv->airbrush_field)
            for (int s : mv->airbrush_field->slots())
                slots.push_back(s);
        volumes.push_back({ { "index", vi },
                            { "field_revision", spray_revision(mv->airbrush_field) },
                            { "cells", mv->airbrush_field ? mv->airbrush_field->size() : size_t(0) },
                            { "slots", slots },
                            { "grain_mm", job.bake.params.grain_mm },
                            { "seed", job.bake.params.seed },
                            { "touchups", job.result.has_touchups },
                            { "bake",
                              { { "leaves_evaluated", st.leaves_evaluated },
                                { "leaves_airbrushed", st.leaves_airbrushed },
                                { "leaves_speck", st.leaves_speck },
                                { "leaves_mix", st.leaves_mix },
                                { "triangles_owned", st.triangles_owned },
                                { "triangles_touched_up", st.triangles_touched_up },
                                { "leaves_kept", st.leaves_kept },
                                { "grain_wall_mm", st.grain_wall_mm },
                                { "grain_top_mm", st.grain_top_mm },
                                // Always false since #1445 (tops take the requested grain); kept so
                                // the answer's shape does not change for older tablet apps.
                                { "top_tone_fallback", st.top_tone_fallback },
                                { "ms", job.result.bake_ms } } } });
    }
    // The PSA1's paint on the parts it touched that were not sprayed (a sprayed part's bake has it already).
    for (auto& [vi, paint] : plan.apply.paint) {
        if (sprayed.count(vi) || vi < 0 || size_t(vi) >= object.volumes.size() || !object.volumes[size_t(vi)]->is_model_part())
            continue;
        object.volumes[size_t(vi)]->mmu_segmentation_facets.set_data(std::move(paint));
    }
    plan.apply.paint.clear();
    plan.jobs.clear();
    return volumes;
}

nlohmann::json spray_answer(const std::string& revision, const std::string& undo_label, size_t triangles, const nlohmann::json& volumes,
                            const nlohmann::json& cost)
{
    return { { "ok", true }, { "revision", revision }, { "undo_label", undo_label }, { "triangles", triangles },
             { "volumes", volumes }, { "cost", cost } };
}

nlohmann::json spray_cost_json(const AB::CostJobResult* cost, bool swap_assumed)
{
    if (cost == nullptr)
        return nullptr;
    const AB::AirbrushCost& c = cost->cost;
    return { { "swaps", c.swaps },
             { "layers", c.layers },
             { "multi_tool_layers", c.multi_tool_layers },
             { "purge_mm3", c.purge_mm3 },
             { "purge_g", c.purge_g },
             { "swap_seconds", c.swap_seconds },
             { "swap_time_assumed", swap_assumed },
             { "warn_purge", cost->warning.purge },
             { "warn_time", cost->warning.time },
             { "ms", cost->ms } };
}

// ---- JSON ----

static nlohmann::json matrix_json(const Transform3d& t)
{
    // Column-major, 16 numbers, as Metal / simd_double4x4 take them.
    nlohmann::json m = nlohmann::json::array();
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            m.push_back(t.matrix()(r, c));
    return m;
}

static size_t mesh_bytes(const VolumeSnapshot& v) { return 12 + v.vertices() * 12 + v.triangles() * 12; }

nlohmann::json objects_json(const std::vector<ObjectSnapshot>& objects)
{
    nlohmann::json j;
    j["max_triangles"] = MAX_TRIANGLES;
    j["objects"]       = nlohmann::json::array();
    for (const ObjectSnapshot& o : objects) {
        nlohmann::json jo;
        jo["key"]      = o.key;
        jo["obj"]      = o.index;
        jo["name"]     = o.name;
        jo["plate"]    = o.plate;
        jo["extruder"] = o.extruder;
        jo["volumes"]  = nlohmann::json::array();
        size_t bytes = 0;
        bool   painted = false, airbrushed = false;
        for (const VolumeSnapshot& v : o.volumes) {
            nlohmann::json jv;
            jv["index"]      = v.index;
            jv["name"]       = v.name;
            jv["type"]       = volume_type_name(v.type);
            jv["triangles"]  = v.triangles();
            jv["painted"]    = v.painted;
            jv["airbrushed"] = v.airbrushed;
            jv["image_fill"] = v.image_fill;
            jv["extruder"]   = v.extruder;
            jo["volumes"].push_back(jv);
            if (v.paintable()) {
                bytes += mesh_bytes(v);
                painted    = painted || v.painted;
                airbrushed = airbrushed || v.airbrushed;
            }
        }
        const size_t triangles = o.paint_triangles();
        jo["triangles"]  = triangles;
        jo["painted"]    = painted;
        jo["airbrushed"] = airbrushed;
        // The meshes the app downloads; the painting comes on top (about 40 bytes per painted piece).
        jo["size_estimate"] = bytes;
        jo["paintable"]     = triangles > 0 && triangles <= MAX_TRIANGLES;
        if (triangles == 0)
            jo["reason"] = "no model parts";
        else if (triangles > MAX_TRIANGLES)
            jo["reason"] = "too many triangles";
        j["objects"].push_back(jo);
    }
    return j;
}

// The options that decide how deep paint goes into the print (PrintConfig, Multimaterial page).
static const char* const PAINT_DEPTH_KEYS[] = { "paint_depth_mode", "paint_depth_walls", "paint_depth_mm", "paint_infill_override",
                                                "paint_depth_solid_interfaces", "mmu_segmented_region_interlocking_depth" };

static const char* option_type_name(ConfigOptionType t)
{
    switch (t) {
    case coFloat: return "float";
    case coInt: return "int";
    case coBool: return "bool";
    case coEnum: return "enum";
    case coString: return "string";
    case coPercent: return "percent";
    default: return "other";
    }
}

static nlohmann::json option_value_json(const ConfigOption* opt)
{
    switch (opt->type()) {
    case coFloat:
    case coPercent: return opt->getFloat();
    case coInt: return opt->getInt();
    case coBool: return opt->getBool();
    default: return opt->serialize(); // enums by name
    }
}

nlohmann::json paint_depth_json(const DynamicPrintConfig& print, const DynamicPrintConfig& object)
{
    nlohmann::json j;
    j["definitions"] = nlohmann::json::array();
    j["values"]      = nlohmann::json::object();
    for (const char* key : PAINT_DEPTH_KEYS) {
        const ConfigOptionDef* def = print_config_def.get(key);
        if (def == nullptr)
            continue;
        nlohmann::json d;
        d["key"]     = key;
        d["type"]    = option_type_name(def->type);
        d["label"]   = def->label;
        d["tooltip"] = def->tooltip;
        if (!def->sidetext.empty())
            d["unit"] = def->sidetext;
        if (def->min > -FLT_MAX)
            d["min"] = def->min;
        if (def->max < FLT_MAX)
            d["max"] = def->max;
        if (def->type == coEnum) {
            d["enum_values"] = def->enum_values;
            d["enum_labels"] = def->enum_labels;
        }
        j["definitions"].push_back(d);
        const ConfigOption* opt = object.option(key);
        if (opt == nullptr)
            opt = print.option(key);
        if (opt == nullptr && def->default_value)
            opt = def->default_value.get();
        if (opt != nullptr)
            j["values"][key] = option_value_json(opt);
    }
    return j;
}

nlohmann::json session_json(const std::string& id, const std::string& rev, const ObjectSnapshot& object,
                            const std::vector<PaletteSlot>& palette, const nlohmann::json& paint_depth)
{
    nlohmann::json j;
    j["session"]  = id;
    j["revision"] = rev;
    j["object"]   = { { "key", object.key }, { "obj", object.index }, { "name", object.name }, { "plate", object.plate },
                      { "extruder", object.extruder } };
    j["volumes"]  = nlohmann::json::array();
    for (const VolumeSnapshot& v : object.volumes) {
        if (!v.paintable())
            continue;
        nlohmann::json jv;
        jv["index"]      = v.index;
        jv["name"]       = v.name;
        jv["triangles"]  = v.triangles();
        jv["vertices"]   = v.vertices();
        jv["mesh_hash"]  = mesh_hash(v.mesh);
        jv["mesh_bytes"] = mesh_bytes(v);
        jv["painted"]    = v.painted;
        jv["airbrushed"] = v.airbrushed;
        jv["image_fill"] = v.image_fill;
        jv["extruder"]   = v.extruder;
        jv["matrix"]     = matrix_json(v.matrix);
        j["volumes"].push_back(jv);
    }
    j["instances"] = nlohmann::json::array();
    for (const Transform3d& t : object.instances)
        j["instances"].push_back(matrix_json(t));
    j["palette"] = nlohmann::json::array();
    for (size_t i = 0; i < palette.size(); ++i)
        j["palette"].push_back({ { "id", i + 1 }, { "color", palette[i].color }, { "type", palette[i].type }, { "preset", palette[i].preset } });
    j["paint_depth"] = paint_depth;
    j["caps"]        = { { "triangles", MAX_TRIANGLES }, { "leaves", MAX_LEAVES } };
    j["formats"]     = { { "mesh", "psmesh1" }, { "paint", "pspaint1" } };
    return j;
}

} // namespace PaintV1
} // namespace GUI
} // namespace Slic3r
