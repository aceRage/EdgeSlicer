// paint_v1 (pen colouring H1), the read side of tablet paint sessions: the JSON of GET
// /api/paint/objects and GET /api/paint/sessions/{id}, the psmesh1 / pspaint1 bodies, the hashes and
// the revision. The hub's allow-list and /pair entries are in remote_hub_tests.cpp ([paint_v1]).
//
// The fixtures in tests/slic3rutils/paint_v1/ are what the producers answer for one painted cube;
// the app copies them verbatim to EdgeSlicerApp tools/paint_v1/fixtures/hub. To rewrite them after a
// deliberate change: PAINT_V1_WRITE_FIXTURES=1 slic3rutils_tests "[paint_v1]".

#include <catch2/catch.hpp>

#include "slic3r/GUI/RemotePaintV1.hpp"

#include "libslic3r/Airbrush/AirbrushBake.hpp"
#include "libslic3r/Airbrush/AirbrushField.hpp"
#include "libslic3r/Airbrush/AirbrushSession.hpp"
#include "libslic3r/ImageFill.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include <boost/nowide/cstdlib.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <cstring>
#include <functional>
#include <set>
#include <sstream>
#include <string>
#include <tuple>

using namespace Slic3r;
using namespace Slic3r::GUI;
using json = nlohmann::json;
using Catch::Matchers::WithinAbs;

namespace {

const std::string FIXTURES = PAINT_V1_FIXTURES_DIR;

bool write_fixtures()
{
    const char* v = boost::nowide::getenv("PAINT_V1_WRITE_FIXTURES");
    return v != nullptr && std::string(v) == "1";
}

std::string read_file(const std::string& name)
{
    boost::nowide::ifstream in(FIXTURES + "/" + name, std::ios::binary);
    REQUIRE(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void write_file(const std::string& name, const std::string& data)
{
    boost::nowide::ofstream out(FIXTURES + "/" + name, std::ios::binary);
    REQUIRE(out.good());
    out << data;
    WARN("rewrote fixture " << name);
}

// Structural equality as in slice_v1_tests.cpp: the same keys, array lengths, strings and booleans,
// numbers within 1e-6.
void require_same(const json& got, const json& want, const std::string& where = "$")
{
    INFO(where << ": got " << got.dump() << ", want " << want.dump());
    if (want.is_number()) {
        REQUIRE(got.is_number());
        REQUIRE(std::abs(got.get<double>() - want.get<double>()) < 1e-6);
        return;
    }
    REQUIRE(got.type() == want.type());
    if (want.is_object()) {
        for (auto it = want.begin(); it != want.end(); ++it) {
            INFO("missing key " << it.key());
            REQUIRE(got.contains(it.key()));
            require_same(got.at(it.key()), it.value(), where + "." + it.key());
        }
        for (auto it = got.begin(); it != got.end(); ++it) {
            INFO("unexpected key " << it.key());
            REQUIRE(want.contains(it.key()));
        }
    } else if (want.is_array()) {
        REQUIRE(got.size() == want.size());
        for (size_t i = 0; i < want.size(); ++i)
            require_same(got.at(i), want.at(i), where + "[" + std::to_string(i) + "]");
    } else {
        REQUIRE(got == want);
    }
}

void compare_json_fixture(const json& got, const std::string& name)
{
    if (write_fixtures())
        write_file(name, got.dump(2) + "\n");
    require_same(got, json::parse(read_file(name)));
}

uint32_t u32_at(const std::string& b, size_t at)
{
    REQUIRE(at + 4 <= b.size());
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i)
        v |= uint32_t(uint8_t(b[at + i])) << (8 * i);
    return v;
}

float f32_at(const std::string& b, size_t at)
{
    const uint32_t u = u32_at(b, at);
    float          f;
    std::memcpy(&f, &u, 4);
    return f;
}

// The facet of the cube's top (z = 20) that contains (x, y).
int top_facet_at(const indexed_triangle_set& its, float x, float y)
{
    for (size_t t = 0; t < its.indices.size(); ++t) {
        if (its_face_normal(its, int(t)).z() < 0.9f)
            continue;
        const Vec3f a = its.vertices[its.indices[t][0]], b = its.vertices[its.indices[t][1]], c = its.vertices[its.indices[t][2]];
        auto side = [x, y](const Vec3f& p, const Vec3f& q) { return (q.x() - p.x()) * (y - p.y()) - (q.y() - p.y()) * (x - p.x()); };
        const float s0 = side(a, b), s1 = side(b, c), s2 = side(c, a);
        if ((s0 >= 0 && s1 >= 0 && s2 >= 0) || (s0 <= 0 && s1 <= 0 && s2 <= 0))
            return int(t);
    }
    return -1;
}

// One object "Cube": a 20 mm cube (volume 0, filament 1) painted with filament 2 on facet 0 and a
// 2 mm brush dot of filament 3 on its top, and a 5 mm modifier cube (volume 1). One instance at
// (100, 100, 0).
struct PaintedCube
{
    Model        model;
    ModelObject* object { nullptr };
    int          dot_facet { -1 };

    PaintedCube()
    {
        object       = model.add_object();
        object->name = "Cube";
        object->config.set_key_value("extruder", new ConfigOptionInt(1));
        ModelVolume* part = object->add_volume(TriangleMesh(its_make_cube(20, 20, 20)), ModelVolumeType::MODEL_PART, false);
        part->name        = "Cube";
        ModelVolume* mod  = object->add_volume(TriangleMesh(its_make_cube(5, 5, 5)), ModelVolumeType::PARAMETER_MODIFIER, false);
        mod->name         = "Modifier";
        ModelInstance* inst = object->add_instance();
        inst->set_offset(Vec3d(100, 100, 0));

        const indexed_triangle_set& its = part->mesh().its;
        dot_facet                       = top_facet_at(its, 5.f, 6.f);
        REQUIRE(dot_facet >= 0);
        REQUIRE(dot_facet != 0);
        TriangleSelector sel(part->mesh());
        sel.set_facet(0, EnforcerBlockerType::Extruder2);
        const Vec3f dot(5.f, 6.f, 20.f);
        sel.select_patch(dot_facet,
                         TriangleSelector::SinglePointCursor::cursor_factory(dot, Vec3f(5.f, 6.f, 100.f), 2.f,
                                                                             TriangleSelector::CursorType::CIRCLE, Transform3d::Identity(),
                                                                             TriangleSelector::ClippingPlane()),
                         EnforcerBlockerType::Extruder3, Transform3d::Identity(), true);
        part->mmu_segmentation_facets.set(sel);
    }

    PaintV1::ObjectSnapshot snapshot(bool with_paint = true) const { return PaintV1::snapshot(*object, 0, 0, with_paint); }
};

std::vector<PaintV1::PaletteSlot> palette()
{
    return { { "#FFFFFF", "PLA", "Generic PLA" }, { "#FF0000", "PLA", "Generic PLA" }, { "#0000FF", "PETG", "Generic PETG" } };
}

json paint_depth()
{
    DynamicPrintConfig print = DynamicPrintConfig::full_print_config();
    DynamicPrintConfig object;
    object.set_key_value("paint_depth_mm", new ConfigOptionFloat(1.2));
    return PaintV1::paint_depth_json(print, object);
}

// Keys are ObjectIDs, which depend on what else the test run made: the fixtures say "o?".
json without_keys(json j)
{
    if (j.contains("objects"))
        for (json& o : j["objects"])
            o["key"] = "o?";
    if (j.contains("object"))
        j["object"]["key"] = "o?";
    return j;
}

} // namespace

TEST_CASE("paint_v1: the object list", "[paint_v1]")
{
    PaintedCube c;
    const json  j = PaintV1::objects_json({ c.snapshot(false) });
    REQUIRE(j["objects"].size() == 1);
    const json& o = j["objects"][0];
    CHECK(o["key"].get<std::string>() == PaintV1::object_key(*c.object));
    CHECK(o["key"].get<std::string>().front() == 'o');
    CHECK(o["triangles"] == 12);  // the modifier is not counted
    CHECK(o["painted"] == true);
    CHECK(o["airbrushed"] == false);
    CHECK(o["paintable"] == true);
    CHECK(o["size_estimate"] == 12 + 8 * 12 + 12 * 12);
    CHECK(o["volumes"][1]["type"] == "modifier");
    CHECK(j["max_triangles"] == PaintV1::MAX_TRIANGLES);
    compare_json_fixture(without_keys(j), "objects.json");
}

TEST_CASE("paint_v1: an object without its own filament reports filament 1", "[paint_v1]")
{
    PaintedCube c;
    c.object->config.erase("extruder");
    const PaintV1::ObjectSnapshot s = c.snapshot(false);
    CHECK(s.extruder == 1);
    CHECK(s.volumes[0].extruder == 1);
    c.object->config.set_key_value("extruder", new ConfigOptionInt(3));
    CHECK(c.snapshot(false).volumes[0].extruder == 3);
    c.object->volumes[0]->config.set_key_value("extruder", new ConfigOptionInt(2));
    CHECK(c.snapshot(false).volumes[0].extruder == 2);
}

TEST_CASE("paint_v1: an object over the triangle cap is listed but not paintable", "[paint_v1]")
{
    TriangleMesh big;
    big.its.vertices.resize(3, Vec3f::Zero());
    big.its.indices.assign(PaintV1::MAX_TRIANGLES + 1, stl_triangle_vertex_indices(0, 1, 2));
    PaintV1::ObjectSnapshot o;
    o.key = "o1";
    PaintV1::VolumeSnapshot v;
    v.type = ModelVolumeType::MODEL_PART;
    v.mesh = std::make_shared<const TriangleMesh>(std::move(big));
    o.volumes.push_back(v);
    json j = PaintV1::objects_json({ o });
    CHECK(j["objects"][0]["paintable"] == false);
    CHECK(j["objects"][0]["reason"] == "too many triangles");

    PaintV1::ObjectSnapshot empty;
    empty.key = "o2";
    j         = PaintV1::objects_json({ empty });
    CHECK(j["objects"][0]["paintable"] == false);
    CHECK(j["objects"][0]["reason"] == "no model parts");
}

TEST_CASE("paint_v1: the session answer", "[paint_v1]")
{
    PaintedCube                   c;
    const PaintV1::ObjectSnapshot s   = c.snapshot();
    const std::string             rev = PaintV1::revision(s, palette());
    CHECK(rev.size() == 16);
    const json j = PaintV1::session_json("0123456789abcdef", rev, s, palette(), paint_depth());
    REQUIRE(j["volumes"].size() == 1); // model parts only
    CHECK(j["volumes"][0]["index"] == 0);
    CHECK(j["volumes"][0]["mesh_hash"] == PaintV1::mesh_hash(c.object->volumes[0]->mesh().its));
    CHECK(j["instances"][0][12] == 100); // column-major: the offset is entries 12..14
    CHECK(j["palette"][2]["id"] == 3);
    CHECK_THAT(j["paint_depth"]["values"]["paint_depth_mm"].get<double>(), WithinAbs(1.2, 1e-9)); // the object's own
    CHECK(j["paint_depth"]["values"].contains("paint_depth_mode"));     // else the preset's
    CHECK(j["caps"]["leaves"] == PaintV1::MAX_LEAVES);
    compare_json_fixture(without_keys(j), "session.json");
}

TEST_CASE("paint_v1: the mesh body and its hash", "[paint_v1]")
{
    PaintedCube                 c;
    const indexed_triangle_set& its  = c.object->volumes[0]->mesh().its;
    const std::string           body = PaintV1::encode_mesh(its);
    REQUIRE(body.size() == 12 + its.vertices.size() * 12 + its.indices.size() * 12);
    CHECK(body.substr(0, 4) == "PSM1");
    CHECK(u32_at(body, 4) == its.vertices.size());
    CHECK(u32_at(body, 8) == its.indices.size());
    for (size_t i = 0; i < its.vertices.size(); ++i)
        for (int k = 0; k < 3; ++k)
            CHECK(f32_at(body, 12 + 12 * i + 4 * k) == its.vertices[i][k]);
    const size_t at = 12 + 12 * its.vertices.size();
    for (size_t t = 0; t < its.indices.size(); ++t)
        for (int k = 0; k < 3; ++k)
            CHECK(u32_at(body, at + 12 * t + 4 * k) == uint32_t(its.indices[t][k]));

    // The hash is SHA-256 of the body after the header, streamed or not, cached or not.
    const std::string h = image_fill_sha256_hex(reinterpret_cast<const uint8_t*>(body.data()) + 12, body.size() - 12);
    CHECK(PaintV1::mesh_hash(its) == h);
    CHECK(PaintV1::mesh_hash(c.object->volumes[0]->mesh_ptr()) == h);
    CHECK(PaintV1::mesh_hash(c.object->volumes[0]->mesh_ptr()) == h);
    CHECK(PaintV1::mesh_hash(c.object->volumes[1]->mesh_ptr()) != h);

    if (write_fixtures())
        write_file("cube_mesh.psmesh", body);
    CHECK(read_file("cube_mesh.psmesh") == body);
}

TEST_CASE("paint_v1: the painting body", "[paint_v1]")
{
    PaintedCube                   c;
    const PaintV1::ObjectSnapshot s    = c.snapshot();
    const std::string             body = PaintV1::encode_paint(*s.volumes[0].mesh, s.volumes[0].paint);
    CHECK(body.substr(0, 4) == "PSP1");
    REQUIRE(u32_at(body, 4) == 2);
    size_t                at = 8;
    std::map<uint32_t, std::set<uint32_t>> sources;
    std::map<uint32_t, double>             area;
    for (int k = 0; k < 2; ++k) {
        const uint32_t state = u32_at(body, at), n = u32_at(body, at + 4);
        at += 8;
        REQUIRE(n > 0);
        for (uint32_t t = 0; t < n; ++t) {
            Vec3f p[3];
            for (int v = 0; v < 3; ++v)
                p[v] = Vec3f(f32_at(body, at + 36 * t + 12 * v), f32_at(body, at + 36 * t + 12 * v + 4), f32_at(body, at + 36 * t + 12 * v + 8));
            area[state] += 0.5 * (p[1] - p[0]).cross(p[2] - p[0]).norm();
        }
        at += 36 * n;
        for (uint32_t t = 0; t < n; ++t)
            sources[state].insert(u32_at(body, at + 4 * t));
        at += 4 * n;
    }
    CHECK(at == body.size());
    // Filament 2: facet 0 whole (half of a 20 mm face).
    CHECK(sources[2] == std::set<uint32_t> { 0 });
    CHECK_THAT(area[2], WithinAbs(200., 1e-3));
    // Filament 3: the dot, split pieces of top facets only, roughly a 2 mm disc.
    REQUIRE(sources[3].count(uint32_t(c.dot_facet)) == 1);
    for (uint32_t f : sources[3])
        CHECK(its_face_normal(s.volumes[0].mesh->its, int(f)).z() > 0.9f);
    CHECK(area[3] > 0.5 * M_PI * 4.);
    CHECK(area[3] < 2.0 * M_PI * 4.);

    // Unpainted: just the header.
    const std::string none = PaintV1::encode_paint(*s.volumes[0].mesh, TriangleSelector::TriangleSplittingData());
    CHECK(none.size() == 8);
    CHECK(u32_at(none, 4) == 0);

    // Compared by value: splitting is float work, and the Windows and Mac builds need not agree to
    // the last bit on every corner.
    if (write_fixtures())
        write_file("cube_paint.pspaint", body);
    const std::string want = read_file("cube_paint.pspaint");
    REQUIRE(want.size() == body.size());
    for (size_t i = 0; i < body.size(); i += 4) {
        if (u32_at(want, i) == u32_at(body, i))
            continue;
        INFO("byte " << i);
        CHECK_THAT(f32_at(body, i), WithinAbs(f32_at(want, i), 1e-5));
    }
}

TEST_CASE("paint_v1: the revision follows paint, meshes and the palette, not transforms", "[paint_v1]")
{
    PaintedCube       c;
    const std::string rev = PaintV1::revision(c.snapshot(), palette());
    CHECK(PaintV1::revision(c.snapshot(), palette()) == rev);

    // moving the instance: same
    c.object->instances[0]->set_offset(Vec3d(50, 50, 0));
    CHECK(PaintV1::revision(c.snapshot(), palette()) == rev);

    // a filament colour: changed
    auto other = palette();
    other[1].color = "#00FF00";
    CHECK(PaintV1::revision(c.snapshot(), other) != rev);

    // the paint: changed
    const std::string painted = PaintV1::paint_hash(c.object->volumes[0]->mmu_segmentation_facets.get_data());
    c.object->volumes[0]->mmu_segmentation_facets.reset();
    CHECK(PaintV1::paint_hash(c.object->volumes[0]->mmu_segmentation_facets.get_data()) != painted);
    CHECK(PaintV1::revision(c.snapshot(), palette()) != rev);

    // the volume set: changed
    PaintedCube d;
    const std::string rev_d = PaintV1::revision(d.snapshot(), palette());
    d.object->delete_volume(1);
    CHECK(PaintV1::revision(d.snapshot(), palette()) != rev_d);
}

TEST_CASE("paint_v1: session ids", "[paint_v1]")
{
    std::set<std::string> seen;
    for (int i = 0; i < 100; ++i) {
        const std::string id = PaintV1::new_session_id();
        CHECK(PaintV1::is_session_id(id));
        seen.insert(id);
    }
    CHECK(seen.size() == 100);
    CHECK_FALSE(PaintV1::is_session_id(""));
    CHECK_FALSE(PaintV1::is_session_id("0123456789ABCDEF"));
    CHECK_FALSE(PaintV1::is_session_id("0123456789abcde"));
    CHECK_FALSE(PaintV1::is_session_id("0123456789abcdeg"));
    CHECK(PaintV1::volume_type_name(ModelVolumeType::MODEL_PART) == "model_part");
    CHECK(PaintV1::volume_type_name(ModelVolumeType::PRECISE_SEAM_LEFT) == "seam_modifier");
}

// ---- H2: apply ----

namespace {

PaintV1::ApplyRequest cube_request(const PaintV1::ObjectSnapshot& s, const std::string& revision, std::vector<PaintWireTree> trees)
{
    PaintV1::ApplyRequest req;
    req.revision = revision;
    PaintV1::ApplyVolume v;
    v.index     = 0;
    v.triangles = uint32_t(s.volumes[0].triangles());
    v.mesh_hash = PaintV1::mesh_hash(s.volumes[0].mesh);
    v.trees     = std::move(trees);
    req.volumes.push_back(std::move(v));
    return req;
}

} // namespace

TEST_CASE("paint_v1 apply: the body round-trips and bad bodies are refused", "[paint_v1]")
{
    PaintedCube                   c;
    const PaintV1::ObjectSnapshot s   = c.snapshot();
    const PaintV1::ApplyRequest   req = cube_request(s, PaintV1::revision(s, palette()), { { 3, { 2 } }, { 5, { 0xFF, 1, 0, 3, 0 } } });
    const std::string             body = PaintV1::encode_apply(req);
    CHECK(body.substr(0, 4) == "PSA1");
    PaintV1::ApplyRequest back;
    std::string           error;
    REQUIRE(PaintV1::decode_apply(body, back, error));
    CHECK(back.revision == req.revision);
    REQUIRE(back.volumes.size() == 1);
    CHECK(back.volumes[0].mesh_hash == req.volumes[0].mesh_hash);
    CHECK(back.volumes[0].trees == req.volumes[0].trees);

    CHECK_FALSE(PaintV1::decode_apply("", back, error));
    CHECK_FALSE(PaintV1::decode_apply("PSA2" + body.substr(4), back, error));
    CHECK_FALSE(PaintV1::decode_apply(body.substr(0, body.size() - 1), back, error));
    CHECK_FALSE(PaintV1::decode_apply(body + "x", back, error));
    std::string upper = body;
    upper[4] = 'A'; // revisions are lowercase hex
    CHECK_FALSE(PaintV1::decode_apply(upper, back, error));
    PaintV1::ApplyRequest twice = req;
    twice.volumes.push_back(req.volumes[0]);
    CHECK_FALSE(PaintV1::decode_apply(PaintV1::encode_apply(twice), back, error));
    CHECK(error.find("twice") != std::string::npos);
    std::string huge = body.substr(0, 20) + std::string("\xff\xff\xff\x7f", 4);
    CHECK_FALSE(PaintV1::decode_apply(huge, back, error)); // a lying count is refused before allocating

    // The app's encoder is checked against this body (tools/paint_v1/fixtures/hub/apply_cube.psapply).
    if (write_fixtures())
        write_file("apply_cube.psapply", body);
    CHECK(read_file("apply_cube.psapply") == body);
}

TEST_CASE("paint_v1 apply: on the current revision the touched triangles change and nothing else", "[paint_v1]")
{
    PaintedCube                   c;
    const PaintV1::ObjectSnapshot s   = c.snapshot();
    const std::string             rev = PaintV1::revision(s, palette());
    const auto plan = PaintV1::plan_apply(cube_request(s, rev, { { 0, { 0 } }, { 3, { 2 } } }), s, rev, nullptr, 3);
    REQUIRE(plan.status == 200);
    REQUIRE(plan.paint.size() == 1);
    CHECK(plan.triangles == 2);
    const auto& before = s.volumes[0].paint;
    const auto& after  = plan.paint[0].second;
    for (int t = 0; t < 12; ++t) {
        INFO("triangle " << t);
        if (t == 0 || t == 3)
            continue;
        CHECK(paint_wire_triangle_bits(after, t) == paint_wire_triangle_bits(before, t));
    }
    CHECK(paint_wire_triangle_bits(after, 0).empty()); // cleared
    CHECK_FALSE(paint_wire_triangle_bits(after, 3).empty());
    CHECK(after.used_states[3]); // the brush dot (filament 3) stays
    CHECK(after.used_states[2]); // triangle 3 is filament 2 now

    // An empty diff changes nothing at all.
    const auto none = PaintV1::plan_apply(cube_request(s, rev, {}), s, rev, nullptr, 3);
    REQUIRE(none.status == 200);
    CHECK(none.paint[0].second == before);
}

TEST_CASE("paint_v1 apply: refusals change nothing", "[paint_v1]")
{
    PaintedCube                   c;
    const PaintV1::ObjectSnapshot s   = c.snapshot();
    const std::string             rev = PaintV1::revision(s, palette());
    auto status = [&](const PaintV1::ApplyRequest& req, size_t filaments = 3) {
        const auto plan = PaintV1::plan_apply(req, s, rev, nullptr, filaments);
        if (plan.status != 200) CHECK(plan.paint.empty());
        return plan.status;
    };
    CHECK(status(cube_request(s, rev, { { 3, { 4 } } })) == 400);                  // filament 4 of 3
    CHECK(status(cube_request(s, rev, { { 3, { 4 } } }), 4) == 200);
    CHECK(status(cube_request(s, rev, { { 3, { 0xFF, 1, 1, 1, 1 } } })) == 400);   // not in normal form
    CHECK(status(cube_request(s, rev, { { 12, { 1 } } })) == 400);                 // past the mesh
    CHECK(status(cube_request(s, rev, { { 5, { 1 } }, { 3, { 1 } } })) == 400);    // not ascending
    auto modifier = cube_request(s, rev, { { 3, { 1 } } });
    modifier.volumes[0].index = 1;
    CHECK(status(modifier) == 400);                                                // not a model part
    auto changed = cube_request(s, rev, { { 3, { 1 } } });
    changed.volumes[0].mesh_hash = std::string(64, 'a');
    CHECK(status(changed) == 409);                                                 // the mesh changed
    PaintV1::ApplyRequest empty;
    empty.revision = rev;
    CHECK(status(empty) == 400);
}

TEST_CASE("paint_v1 apply: the per-triangle merge after the PC painted too", "[paint_v1]")
{
    PaintedCube                   c;
    const PaintV1::ObjectSnapshot then     = c.snapshot();
    const std::string             then_rev = PaintV1::revision(then, palette());
    const PaintV1::PaintByVolume  base     = PaintV1::paint_by_volume(then);

    // Meanwhile the PC repaints triangle 0 (filament 2 -> 1).
    {
        TriangleSelector sel(c.object->volumes[0]->mesh());
        sel.deserialize(c.object->volumes[0]->mmu_segmentation_facets.get_data());
        sel.set_facet(0, EnforcerBlockerType::Extruder1);
        c.object->volumes[0]->mmu_segmentation_facets.set(sel);
    }
    const PaintV1::ObjectSnapshot now     = c.snapshot();
    const std::string             now_rev = PaintV1::revision(now, palette());
    REQUIRE(now_rev != then_rev);

    // The tablet painted triangle 3 only: merged onto the PC's new paint.
    const auto merged = PaintV1::plan_apply(cube_request(then, then_rev, { { 3, { 2 } } }), now, now_rev, &base, 3);
    REQUIRE(merged.status == 200);
    CHECK(paint_wire_triangle_bits(merged.paint[0].second, 0) == paint_wire_triangle_bits(now.volumes[0].paint, 0));

    // The tablet also painted triangle 0: refused, naming it.
    const auto clash = PaintV1::plan_apply(cube_request(then, then_rev, { { 0, { 3 } }, { 3, { 2 } } }), now, now_rev, &base, 3);
    REQUIRE(clash.status == 409);
    CHECK(clash.paint.empty());
    CHECK(clash.answer["revision"] == now_rev);
    CHECK(clash.answer["conflicts"] == json::parse(R"([{"volume":0,"triangles":[0]}])"));

    // A revision this hub never served: it cannot tell, so it asks for a re-read.
    const auto unknown = PaintV1::plan_apply(cube_request(then, then_rev, { { 3, { 2 } } }), now, now_rev, nullptr, 3);
    CHECK(unknown.status == 409);
    CHECK_FALSE(unknown.answer.contains("conflicts"));
}

// ---- Airbrush P0: an apply keeps the PC's spray, and the tablet's paint becomes touch-ups ----

namespace {

namespace AB = Slic3r::Airbrush;

// A closed box whose faces are regular grids of `step` (shared vertices), so a spray owns a patch of
// small triangles and the tablet can paint some of them (as tu_box in test_airbrush_touchups.cpp).
indexed_triangle_set ab_box(double sx, double sy, double sz, double step)
{
    indexed_triangle_set                    its;
    std::map<std::array<long long, 3>, int> vmap;
    auto vert = [&](const Vec3d& p) {
        const std::array<long long, 3> k = { std::llround(p.x() * 1e4), std::llround(p.y() * 1e4), std::llround(p.z() * 1e4) };
        auto it = vmap.find(k);
        if (it != vmap.end())
            return it->second;
        its.vertices.emplace_back(p.cast<float>());
        const int idx = int(its.vertices.size()) - 1;
        vmap.emplace(k, idx);
        return idx;
    };
    auto tri = [&](int a, int b, int c, const Vec3d& out) {
        const Vec3d pa = its.vertices[a].cast<double>(), pb = its.vertices[b].cast<double>(), pc = its.vertices[c].cast<double>();
        if ((pb - pa).cross(pc - pa).dot(out) < 0.)
            std::swap(b, c);
        its.indices.emplace_back(a, b, c);
    };
    auto grid = [&](const Vec3d& O, const Vec3d& U, const Vec3d& V, int nu, int nv, const Vec3d& out) {
        for (int j = 0; j < nv; ++j)
            for (int i = 0; i < nu; ++i) {
                const int a = vert(O + U * (double(i) / nu) + V * (double(j) / nv));
                const int b = vert(O + U * (double(i + 1) / nu) + V * (double(j) / nv));
                const int c = vert(O + U * (double(i + 1) / nu) + V * (double(j + 1) / nv));
                const int d = vert(O + U * (double(i) / nu) + V * (double(j + 1) / nv));
                tri(a, b, c, out);
                tri(a, c, d, out);
            }
    };
    const int nx = std::max(1, int(std::lround(sx / step))), ny = std::max(1, int(std::lround(sy / step))),
              nz = std::max(1, int(std::lround(sz / step)));
    grid(Vec3d(0, 0, sz), Vec3d(sx, 0, 0), Vec3d(0, sy, 0), nx, ny, Vec3d(0, 0, 1));
    grid(Vec3d(0, 0, 0), Vec3d(sx, 0, 0), Vec3d(0, sy, 0), nx, ny, Vec3d(0, 0, -1));
    grid(Vec3d(0, 0, 0), Vec3d(sx, 0, 0), Vec3d(0, 0, sz), nx, nz, Vec3d(0, -1, 0));
    grid(Vec3d(0, sy, 0), Vec3d(sx, 0, 0), Vec3d(0, 0, sz), nx, nz, Vec3d(0, 1, 0));
    grid(Vec3d(0, 0, 0), Vec3d(0, sy, 0), Vec3d(0, 0, sz), ny, nz, Vec3d(-1, 0, 0));
    grid(Vec3d(sx, 0, 0), Vec3d(0, sy, 0), Vec3d(0, 0, sz), ny, nz, Vec3d(1, 0, 0));
    return its;
}

// A point on the box's top, (x, y) from its corner (add_volume() may centre the mesh).
Vec3f ab_top_point(const indexed_triangle_set& its, float x, float y)
{
    const BoundingBoxf3 bb = bounding_box(its);
    return Vec3f(float(bb.min.x()) + x, float(bb.min.y()) + y, float(bb.max.z()));
}

// The top facet whose centroid is nearest (x, y) from the box's corner.
int ab_top_facet(const indexed_triangle_set& its, float x, float y)
{
    const Vec3f p    = ab_top_point(its, x, y);
    int         best = -1;
    float       bd   = std::numeric_limits<float>::max();
    for (size_t f = 0; f < its.indices.size(); ++f) {
        const Vec3f c = (its.vertices[its.indices[f][0]] + its.vertices[its.indices[f][1]] + its.vertices[its.indices[f][2]]) / 3.f;
        if (std::abs(c.z() - p.z()) > 1e-3f)
            continue;
        const float d = (c - p).squaredNorm();
        if (d < bd) {
            bd   = d;
            best = int(f);
        }
    }
    return best;
}

// Painted area of `state` on `facet`, and whether `facet` is all `state`.
double ab_area(const ModelVolume& vol, int state, int facet)
{
    TriangleSelector sel(vol.mesh());
    sel.deserialize(vol.mmu_segmentation_facets.get_data(), true);
    std::vector<int>           src;
    const indexed_triangle_set f = sel.get_facets_strict(EnforcerBlockerType(state), &src);
    double                     a = 0.;
    for (size_t k = 0; k < f.indices.size() && k < src.size(); ++k)
        if (src[k] == facet) {
            const Vec3f p = f.vertices[f.indices[k][0]], q = f.vertices[f.indices[k][1]], r = f.vertices[f.indices[k][2]];
            a += 0.5 * double((q - p).cross(r - p).norm());
        }
    return a;
}
bool ab_fully(const ModelVolume& vol, int state, int facet)
{
    const indexed_triangle_set& its = vol.mesh().its;
    const Vec3f a = its.vertices[its.indices[facet][0]], b = its.vertices[its.indices[facet][1]], c = its.vertices[its.indices[facet][2]];
    return std::abs(ab_area(vol, state, facet) - 0.5 * double((b - a).cross(c - a).norm())) < 1e-6;
}

// `field` with one more dab of slot `slot` (0 = filament 2, 1 = filament 3) at (x, y) on the top, as
// a stroke in the PC's Airbrush tool adds to its working field.
std::shared_ptr<AB::AirbrushField> ab_sprayed(const ModelVolume& vol, const AB::AirbrushField* field, int slot, float x, float y,
                                              float radius)
{
    auto f = field ? std::make_shared<AB::AirbrushField>(*field) : std::make_shared<AB::AirbrushField>();
    if (f->slots().empty()) {
        f->add_slot(2);
        f->add_slot(3);
    }
    AB::AirbrushSurface surface(vol.mesh().its);
    AB::StrokeParams    sp;
    sp.slot = slot;
    f->begin_stroke(sp);
    AB::Dab d;
    d.center   = ab_top_point(vol.mesh().its, x, y);
    d.radius   = radius;
    d.hardness = 1.f;
    d.flow     = 1.f;
    d.normal   = Vec3f(0.f, 0.f, 1.f);
    f->dab(surface, d);
    f->end_stroke();
    return f;
}

AB::AirbrushBakeParams ab_params(uint32_t seed = 7)
{
    AB::AirbrushBakeParams bp;
    bp.base_filament = 1;
    bp.seed          = seed;
    bp.mix_steps     = 0;
    return bp;
}

// What the PC's Airbrush tool does when a stroke is released and baked (the gizmo's bake job and
// its one "Airbrush" commit): the working field with the new stroke, the volume's field as committed.
AB::BakeJobResult ab_respray(ModelVolume& vol, int slot, float x, float y, float radius)
{
    AB::BakeJob job;
    job.mesh        = vol.mesh_ptr();
    job.field       = ab_sprayed(vol, vol.airbrush_field.get(), slot, x, y, radius);
    job.committed   = vol.airbrush_field;
    job.current     = vol.mmu_segmentation_facets.get_data();
    job.params      = ab_params();
    job.new_strokes = true;
    AB::BakeJobResult r = AB::run_bake_job(job);
    if (r.status == AB::BakeJobResult::Status::Ok)
        AB::commit_bake(vol, r);
    return r;
}

// One object with two 20 x 20 x 10 box parts on filament 1: part 0 sprayed with filament 2 across the
// middle of its top and baked, part 1 unpainted and without a spray.
struct SprayedObject
{
    Model        model;
    ModelObject* object { nullptr };
    ModelVolume* sprayed { nullptr };
    ModelVolume* plain { nullptr };
    int          t_in { -1 };    // under the spray: the tablet paints it filament 3
    int          t_clear { -1 }; // under the spray: the tablet erases it
    int          t_out { -1 };   // far from the spray: the tablet paints it filament 3

    SprayedObject()
    {
        object = model.add_object();
        object->name = "Sprayed";
        object->config.set_key_value("extruder", new ConfigOptionInt(1));
        sprayed       = object->add_volume(TriangleMesh(ab_box(20, 20, 10, 1.)));
        sprayed->name = "Sprayed";
        plain         = object->add_volume(TriangleMesh(ab_box(20, 20, 10, 1.)));
        plain->name   = "Plain";
        object->add_instance();

        sprayed->airbrush_field = ab_sprayed(*sprayed, nullptr, 0, 10.f, 10.f, 4.f);
        REQUIRE(AB::airbrush_bake_volume(*sprayed, ab_params()));
        REQUIRE(AB::airbrush_paint_in_sync(*sprayed));
        REQUIRE(sprayed->airbrush_field->record().baked_known);
        REQUIRE_FALSE(AB::airbrush_has_touchups(*sprayed));

        const indexed_triangle_set& its   = sprayed->mesh().its;
        const auto&                 owned = sprayed->airbrush_field->record().owned;
        t_in    = ab_top_facet(its, 10.3f, 10.6f);
        t_clear = ab_top_facet(its, 7.3f, 7.6f);
        t_out   = ab_top_facet(its, 2.3f, 17.6f);
        REQUIRE(std::binary_search(owned.begin(), owned.end(), t_in));
        REQUIRE(std::binary_search(owned.begin(), owned.end(), t_clear));
        REQUIRE_FALSE(std::binary_search(owned.begin(), owned.end(), t_out));
        REQUIRE(ab_fully(*sprayed, 2, t_in));
        REQUIRE(ab_area(*sprayed, 2, t_clear) > 0.);
        REQUIRE(plain->mmu_segmentation_facets.empty());
        REQUIRE_FALSE(plain->airbrush_field);
    }

    PaintV1::ObjectSnapshot snapshot() const { return PaintV1::snapshot(*object, 0, 0, true); }
};

PaintV1::ApplyRequest ab_request(const PaintV1::ObjectSnapshot& s, const std::string& revision, int volume, std::vector<PaintWireTree> trees)
{
    std::sort(trees.begin(), trees.end(), [](const PaintWireTree& a, const PaintWireTree& b) { return a.first < b.first; });
    PaintV1::ApplyRequest req;
    req.revision = revision;
    PaintV1::ApplyVolume v;
    v.index     = volume;
    v.triangles = uint32_t(s.volumes[size_t(volume)].triangles());
    v.mesh_hash = PaintV1::mesh_hash(s.volumes[size_t(volume)].mesh);
    v.trees     = std::move(trees);
    req.volumes.push_back(std::move(v));
    return req;
}

} // namespace

TEST_CASE("paint_v1 apply: /pair advertises that an apply keeps the Airbrush spray", "[paint_v1][Airbrush]")
{
    const auto& f = PaintV1::pair_features();
    CHECK(std::find(f.begin(), f.end(), "paint_v1_keeps_airbrush") != f.end());
    CHECK(std::find(f.begin(), f.end(), "paint_v1_apply") != f.end());
}

TEST_CASE("paint_v1 apply: an airbrushed part keeps its spray, and the PC's next spray keeps the tablet's paint", "[paint_v1][Airbrush]")
{
    SprayedObject o;
    ModelVolume&  vol = *o.sprayed;
    const std::shared_ptr<const AB::AirbrushField> field     = vol.airbrush_field;
    const auto                                     plain_ts  = o.plain->mmu_segmentation_facets.timestamp();
    const PaintV1::ObjectSnapshot                  s         = o.snapshot();
    const std::string                              rev       = PaintV1::revision(s, palette());
    CHECK(s.volumes[0].airbrushed);

    PaintV1::ApplyPlan plan = PaintV1::plan_apply(ab_request(s, rev, 0, { { o.t_in, { 3 } }, { o.t_clear, { 0 } }, { o.t_out, { 3 } } }), s,
                                                  rev, nullptr, 3);
    REQUIRE(plan.status == 200);
    const json volumes = PaintV1::commit_apply(*o.object, plan);
    CHECK(volumes == json::parse(R"([{"index":0,"airbrush_kept":true,"airbrush_dropped":false}])"));

    // The spray stays exactly as it was; the tablet's paint is in, as touch-ups over it.
    REQUIRE(vol.airbrush_field);
    CHECK(vol.airbrush_field == field);
    CHECK(ab_fully(vol, 3, o.t_in));
    CHECK(ab_area(vol, 2, o.t_clear) == 0.);
    CHECK(ab_fully(vol, 3, o.t_out));
    CHECK_FALSE(AB::airbrush_paint_in_sync(vol));
    CHECK(AB::airbrush_has_touchups(vol));
    CHECK(PaintV1::snapshot(*o.object, 0, 0, false).volumes[0].airbrushed);
    // The part the tablet did not send is untouched.
    CHECK(o.plain->mmu_segmentation_facets.empty());
    CHECK(o.plain->mmu_segmentation_facets.timestamp() == plain_ts);
    CHECK_FALSE(o.plain->airbrush_field);

    SECTION("the PC sprays again elsewhere: the tablet's triangles stay, the new spray applies")
    {
        const AB::BakeJobResult r = ab_respray(vol, 0, 15.f, 4.f, 2.5f);
        REQUIRE(r.status == AB::BakeJobResult::Status::Ok);
        CHECK(r.stats.triangles_touched_up == 2); // t_in and t_clear; t_out is not the spray's
        CHECK(r.has_touchups);
        CHECK(ab_fully(vol, 3, o.t_in));
        CHECK(ab_area(vol, 2, o.t_clear) == 0.);
        CHECK(ab_area(vol, 3, o.t_clear) == 0.);
        CHECK(ab_fully(vol, 3, o.t_out));
        CHECK(ab_area(vol, 2, ab_top_facet(vol.mesh().its, 15.3f, 4.6f)) > 0.);
        CHECK(AB::airbrush_paint_in_sync(vol));
        CHECK(AB::airbrush_has_touchups(vol));
    }

    SECTION("a re-bake with new settings (Reroll) keeps them too")
    {
        AB::AirbrushBakeStats st;
        REQUIRE(AB::airbrush_bake_volume(vol, ab_params(8), {}, &st));
        CHECK(st.triangles_touched_up == 2);
        CHECK(ab_fully(vol, 3, o.t_in));
        CHECK(ab_area(vol, 2, o.t_clear) == 0.);
        CHECK(ab_fully(vol, 3, o.t_out));
    }

    SECTION("new spray over a tablet triangle goes on top of it (newest wins)")
    {
        const AB::BakeJobResult r = ab_respray(vol, 1, 7.3f, 7.6f, 1.f);
        REQUIRE(r.status == AB::BakeJobResult::Status::Ok);
        CHECK(ab_area(vol, 3, o.t_clear) > 0.);
        CHECK(ab_fully(vol, 3, o.t_in));
        CHECK(ab_fully(vol, 3, o.t_out));
    }

    SECTION("Reset to spray replaces them on the spray's own triangles only")
    {
        REQUIRE(AB::airbrush_bake_volume(vol, ab_params(), {}, nullptr, AB::OnForeignPaintEdit::Overwrite));
        CHECK(ab_fully(vol, 2, o.t_in));
        CHECK(ab_area(vol, 2, o.t_clear) > 0.);
        CHECK(ab_fully(vol, 3, o.t_out));
        CHECK_FALSE(AB::airbrush_has_touchups(vol));
    }
}

TEST_CASE("paint_v1 apply: a part without a spray gets the paint and no field; a sprayed part not sent is untouched", "[paint_v1][Airbrush]")
{
    SprayedObject o;
    const std::shared_ptr<const AB::AirbrushField> field    = o.sprayed->airbrush_field;
    const TriangleSelector::TriangleSplittingData  paint    = o.sprayed->mmu_segmentation_facets.get_data();
    const auto                                     paint_ts = o.sprayed->mmu_segmentation_facets.timestamp();
    const PaintV1::ObjectSnapshot                  s        = o.snapshot();
    const std::string                              rev      = PaintV1::revision(s, palette());
    CHECK_FALSE(s.volumes[1].airbrushed);

    PaintV1::ApplyPlan plan = PaintV1::plan_apply(ab_request(s, rev, 1, { { o.t_in, { 2 } } }), s, rev, nullptr, 3);
    REQUIRE(plan.status == 200);
    const json volumes = PaintV1::commit_apply(*o.object, plan);
    CHECK(volumes == json::parse(R"([{"index":1,"airbrush_kept":false,"airbrush_dropped":false}])"));
    CHECK(ab_fully(*o.plain, 2, o.t_in));
    CHECK_FALSE(o.plain->airbrush_field);
    CHECK(o.sprayed->airbrush_field == field);
    CHECK(o.sprayed->mmu_segmentation_facets.get_data() == paint);
    CHECK(o.sprayed->mmu_segmentation_facets.timestamp() == paint_ts);
    CHECK(AB::airbrush_paint_in_sync(*o.sprayed));
}

TEST_CASE("paint_v1 apply: the inset paint of a part stays", "[paint_v1][InsetPaint]")
{
    SprayedObject o;
    {
        TriangleSelector selector(o.plain->mesh());
        selector.set_facet(o.t_in, EnforcerBlockerType::INSET);
        REQUIRE(o.plain->inset_facets.set(selector));
    }
    const TriangleSelector::TriangleSplittingData inset = o.plain->inset_facets.get_data();
    const PaintV1::ObjectSnapshot                 s     = o.snapshot();
    const std::string                             rev   = PaintV1::revision(s, palette());

    PaintV1::ApplyPlan plan = PaintV1::plan_apply(ab_request(s, rev, 1, { { o.t_in, { 2 } } }), s, rev, nullptr, 3);
    REQUIRE(plan.status == 200);
    PaintV1::commit_apply(*o.object, plan);
    CHECK(ab_fully(*o.plain, 2, o.t_in));
    CHECK(o.plain->is_inset_painted());
    CHECK(o.plain->inset_facets.get_data() == inset);
}

TEST_CASE("paint_v1 apply: the no top layers paint of a part stays", "[paint_v1][OpenTopPaint]")
{
    SprayedObject o;
    {
        TriangleSelector selector(o.plain->mesh());
        selector.set_facet(o.t_in, EnforcerBlockerType::OPEN_TOP);
        REQUIRE(o.plain->open_top_facets.set(selector));
    }
    const TriangleSelector::TriangleSplittingData open = o.plain->open_top_facets.get_data();
    const PaintV1::ObjectSnapshot                 s    = o.snapshot();
    const std::string                             rev  = PaintV1::revision(s, palette());

    PaintV1::ApplyPlan plan = PaintV1::plan_apply(ab_request(s, rev, 1, { { o.t_in, { 2 } } }), s, rev, nullptr, 3);
    REQUIRE(plan.status == 200);
    PaintV1::commit_apply(*o.object, plan);
    CHECK(o.plain->is_open_top_painted());
    CHECK(o.plain->open_top_facets.get_data() == open);
}

TEST_CASE("paint_v1 apply: on a sprayed part the conflict rule is unchanged (per triangle, 409 only where the PC changed it too)", "[paint_v1][Airbrush]")
{
    SprayedObject                 o;
    ModelVolume&                  vol      = *o.sprayed;
    const PaintV1::ObjectSnapshot then     = o.snapshot();
    const std::string             then_rev = PaintV1::revision(then, palette());
    const PaintV1::PaintByVolume  base     = PaintV1::paint_by_volume(then);

    // Meanwhile the PC sprays filament 3 over t_in.
    REQUIRE(ab_respray(vol, 1, 10.3f, 10.6f, 1.f).status == AB::BakeJobResult::Status::Ok);
    REQUIRE(ab_area(vol, 3, o.t_in) > 0.);
    const std::shared_ptr<const AB::AirbrushField> field   = vol.airbrush_field;
    const PaintV1::ObjectSnapshot                  now     = o.snapshot();
    const std::string                              now_rev = PaintV1::revision(now, palette());
    REQUIRE(now_rev != then_rev);

    // The tablet painted t_in too: refused, naming it; nothing changes.
    PaintV1::ApplyPlan clash = PaintV1::plan_apply(ab_request(then, then_rev, 0, { { o.t_in, { 1 } }, { o.t_out, { 3 } } }), now, now_rev, &base, 3);
    REQUIRE(clash.status == 409);
    CHECK(clash.paint.empty());
    REQUIRE(clash.answer["conflicts"].size() == 1);
    CHECK(clash.answer["conflicts"][0]["volume"] == 0);
    CHECK(clash.answer["conflicts"][0]["triangles"] == json::array({ o.t_in }));
    CHECK(PaintV1::commit_apply(*o.object, clash).empty());
    CHECK(vol.airbrush_field == field);
    CHECK(AB::airbrush_paint_in_sync(vol));

    // The tablet painted t_out only: merged over the PC's new spray, which stays, field and all.
    PaintV1::ApplyPlan merged = PaintV1::plan_apply(ab_request(then, then_rev, 0, { { o.t_out, { 3 } } }), now, now_rev, &base, 3);
    REQUIRE(merged.status == 200);
    const json volumes = PaintV1::commit_apply(*o.object, merged);
    CHECK(volumes[0]["airbrush_kept"] == true);
    CHECK(vol.airbrush_field == field);
    CHECK(ab_fully(vol, 3, o.t_out));
    CHECK(ab_area(vol, 3, o.t_in) > 0.);
}

// ---- Airbrush P1, hub half H1: the tablet's spray (paint_v1_spray) ----
//
// The wire contract is EdgeSlicer hand-off paint_spray_v1_contract.md. The spray fixtures
// (tests/slic3rutils/paint_v1/spray_*) are the bodies and answers for SprayCube below; the app copies
// them to tools/paint_v1/fixtures/hub. They are built from integer cubes and explicit cells, never from
// dabs or a bake's paint, so they are the same on every platform. To rewrite them after a deliberate
// change: slic3rutils_tests "[.paint_spray_write]".

namespace {

using PaintV1::SprayCell;

constexpr double SPRAY_H = double(AB::AIRBRUSH_CELL_MM);

// The cells of an axis-aligned face (`axis` 0/1/2 at `value`, surface class `cls`) over [a0, a1) x
// [b0, b1) of the other two axes (in order), on the grid with origin 0, all with weights `w`.
std::vector<SprayCell> face_cells(int axis, double value, int cls, double a0, double a1, double b0, double b1, std::array<uint8_t, 8> w)
{
    const int              ia = axis == 0 ? 1 : 0, ib = axis == 2 ? 1 : 2;
    const int32_t          fixed = int32_t(std::floor(value / SPRAY_H));
    std::vector<SprayCell> out;
    for (int32_t a = int32_t(std::floor(a0 / SPRAY_H)); a < int32_t(std::floor(a1 / SPRAY_H)); ++a)
        for (int32_t b = int32_t(std::floor(b0 / SPRAY_H)); b < int32_t(std::floor(b1 / SPRAY_H)); ++b) {
            std::array<int32_t, 3> ijk {};
            ijk[size_t(axis)] = fixed;
            ijk[size_t(ia)]   = a;
            ijk[size_t(ib)]   = b;
            SprayCell c;
            c.i   = ijk[0];
            c.j   = ijk[1];
            c.k   = ijk[2];
            c.cls = uint8_t(cls);
            c.w   = w;
            out.push_back(c);
        }
    return out;
}

uint64_t pc_key(const SprayCell& c) { return AB::AirbrushField::make_key(c.i, c.j, c.k, c.cls); }

std::array<uint8_t, 8> weights(std::initializer_list<uint8_t> w)
{
    std::array<uint8_t, 8> out {};
    std::copy(w.begin(), w.end(), out.begin());
    return out;
}

// The facet of an its_make_cube whose normal is `n` and whose centroid is nearest `p`.
int cube_facet(const indexed_triangle_set& its, const Vec3f& n, const Vec3f& p)
{
    int   best = -1;
    float bd   = std::numeric_limits<float>::max();
    for (size_t f = 0; f < its.indices.size(); ++f) {
        if (its_face_normal(its, int(f)).dot(n) < 0.99f)
            continue;
        const Vec3f c = (its.vertices[its.indices[f][0]] + its.vertices[its.indices[f][1]] + its.vertices[its.indices[f][2]]) / 3.f;
        if ((c - p).squaredNorm() < bd) {
            bd   = (c - p).squaredNorm();
            best = int(f);
        }
    }
    return best;
}

// The painted area of `state` on every facet whose normal is `n`.
double area_on_face(const ModelVolume& vol, int state, const Vec3f& n)
{
    double a = 0.;
    for (size_t f = 0; f < vol.mesh().its.indices.size(); ++f)
        if (its_face_normal(vol.mesh().its, int(f)).dot(n) > 0.99f)
            a += ab_area(vol, state, int(f));
    return a;
}

// One object "SprayCube" (filament 1) of two 20 mm cubes: part 0 carries an Airbrush field made of
// explicit cells - filament 2 at 200 over x 4-8, y 4-8 of its top - not baked yet, part 1 has none.
struct SprayCube
{
    Model        model;
    ModelObject* object { nullptr };
    ModelVolume* part { nullptr };
    ModelVolume* plain { nullptr };

    SprayCube()
    {
        object       = model.add_object();
        object->name = "SprayCube";
        object->config.set_key_value("extruder", new ConfigOptionInt(1));
        part        = object->add_volume(TriangleMesh(its_make_cube(20, 20, 20)), ModelVolumeType::MODEL_PART, false);
        part->name  = "Sprayed";
        plain       = object->add_volume(TriangleMesh(its_make_cube(20, 20, 20)), ModelVolumeType::MODEL_PART, false);
        plain->name = "Plain";
        object->add_instance();
        auto f = std::make_shared<AB::AirbrushField>();
        REQUIRE(f->add_slot(2) == 0);
        for (const SprayCell& c : face_cells(2, 20., 4, 4., 8., 4., 8., weights({ 200 })))
            f->set_cell(pc_key(c), c.w);
        f->set_bake_params(ab_params().to_string());
        part->airbrush_field = f;
    }

    PaintV1::ObjectSnapshot snapshot() const { return PaintV1::snapshot(*object, 0, 0, true); }
};

PaintV1::SprayContext spray_context(size_t filaments = 3)
{
    PaintV1::SprayContext c;
    c.filaments = filaments;
    return c;
}

// A volume of a spray request as the tablet makes it after reading `s`: the grid, revision, grain and
// seed it read, its own slots and cells.
PaintV1::SprayVolume spray_volume(const PaintV1::ObjectSnapshot& s, int index, std::vector<int> slots, std::vector<SprayCell> cells,
                                  const PaintV1::SprayContext& ctx = spray_context())
{
    const PaintV1::VolumeSnapshot& v = s.volumes[size_t(index)];
    PaintV1::SprayVolume           out;
    out.index          = index;
    out.triangles      = uint32_t(v.triangles());
    out.mesh_hash      = PaintV1::mesh_hash(v.mesh);
    out.field_revision = PaintV1::spray_revision(v.field);
    out.cell_mm        = v.field ? v.field->cell_size() : AB::AIRBRUSH_CELL_MM;
    out.origin         = v.field ? v.field->origin() : Vec3d::Zero();
    const PaintV1::SpraySettings st = PaintV1::spray_settings(v.field.get(), ctx.brush);
    out.grain_mm       = st.grain_mm;
    out.seed           = st.seed;
    out.slots          = std::move(slots);
    out.cells          = std::move(cells);
    return out;
}

PaintV1::SprayRequest spray_request(const std::string& revision, std::vector<PaintV1::SprayVolume> volumes)
{
    PaintV1::SprayRequest r;
    r.revision = revision;
    r.volumes  = std::move(volumes);
    return r;
}

// What the instance does with a request off the GUI thread: plan, then bake.
PaintV1::SprayPlan plan_and_bake(const PaintV1::SprayRequest& req, const PaintV1::ObjectSnapshot& s, const PaintV1::PaintByVolume* base = nullptr,
                                 const PaintV1::SprayContext& ctx = spray_context())
{
    // Through the wire first, so every flow below also checks the body.
    PaintV1::SprayRequest back;
    std::string           error;
    REQUIRE(PaintV1::decode_spray_request(PaintV1::encode_spray_request(req), back, error));
    PaintV1::SprayPlan plan = PaintV1::plan_spray(back, s, PaintV1::revision(s, palette()), base, ctx);
    if (plan.status == 200)
        PaintV1::run_spray(plan);
    return plan;
}

// The fixture flow on SprayCube: the tablet sprays filament 3 on the +X wall, glazes 3 over 2 in one top
// cell and erases another, with its slots in its own order (3, 2).
PaintV1::SprayRequest cube_spray_request(const PaintV1::ObjectSnapshot& s)
{
    std::vector<SprayCell> cells = face_cells(0, 20., 0, 4., 6., 4., 6., weights({ 255, 0 }));
    std::vector<SprayCell> top   = face_cells(2, 20., 4, 4., 4.3, 4., 4.3, weights({ 100, 100 }));
    REQUIRE(top.size() == 4);
    cells.push_back(top[0]);                                     // glazed
    SprayCell erased = top[3];
    erased.w         = weights({});
    cells.push_back(erased);                                     // erased
    return spray_request(PaintV1::revision(s, palette()), { spray_volume(s, 0, { 3, 2 }, cells) });
}

// Numbers the bake and the cost estimate produce may differ between compilers; the fixtures pin their
// shape, and the revision after a bake (it hashes the baked paint) is left out the same way.
json spray_answer_shape(json j)
{
    std::function<void(json&)> zero = [&](json& v) {
        if (v.is_number())
            v = 0;
        else if (v.is_structured())
            for (auto& e : v)
                zero(e);
    };
    if (j.contains("volumes"))
        for (json& v : j["volumes"])
            if (v.contains("bake"))
                zero(v["bake"]);
    if (j.contains("cost"))
        zero(j["cost"]);
    if (j.contains("ok"))
        j["revision"] = "?";
    return j;
}

json cube_cost_json(const ModelObject& object)
{
    bool                    assumed = false;
    MixedFilamentManager    mixed;
    const AB::CostJob       job     = AB::make_cost_job(object, 0, DynamicPrintConfig::full_print_config(), mixed, 3, &assumed);
    const AB::CostJobResult r       = AB::run_cost_job(job);
    return PaintV1::spray_cost_json(&r, assumed);
}

// Every spray fixture, by file name.
std::map<std::string, std::string> spray_fixtures()
{
    std::map<std::string, std::string> out;
    {
        SprayCube c;
        out["spray_get_cube.psspray"] = PaintV1::encode_spray(c.part->airbrush_field.get(), AB::BrushSettings());
        out["spray_get_empty.psspray"] = PaintV1::encode_spray(nullptr, AB::BrushSettings());
        const PaintV1::ObjectSnapshot s   = c.snapshot();
        const std::string             rev = PaintV1::revision(s, palette());
        const PaintV1::SprayRequest   req = cube_spray_request(s);
        out["spray_post_cube.psspraypost"] = PaintV1::encode_spray_request(req);
        PaintV1::SprayRequest with_apply = req;
        with_apply.has_apply = true;
        with_apply.apply     = ab_request(s, rev, 1, { { 0, { 3 } } });
        out["spray_post_with_apply.psspraypost"] = PaintV1::encode_spray_request(with_apply);

        PaintV1::SprayPlan plan = plan_and_bake(req, s);
        REQUIRE(plan.status == 200);
        const json volumes = PaintV1::commit_spray(*c.object, plan);
        const json answer  = PaintV1::spray_answer(PaintV1::revision(c.snapshot(), palette()), PaintV1::SPRAY_UNDO_LABEL, 0, volumes,
                                                   cube_cost_json(*c.object));
        out["spray_answer_200.json"] = answer.dump(2) + "\n";
    }
    {
        // The PC sprayed the part again after the tablet read it.
        SprayCube                     c;
        const PaintV1::ObjectSnapshot then = c.snapshot();
        auto                          f    = std::make_shared<AB::AirbrushField>(*c.part->airbrush_field);
        f->set_cell(pc_key(face_cells(2, 20., 4, 12., 12.2, 12., 12.2, {})[0]), weights({ 255 }));
        c.part->airbrush_field = f;
        const PaintV1::ObjectSnapshot now  = c.snapshot();
        const PaintV1::SprayPlan      plan = plan_and_bake(cube_spray_request(then), now);
        REQUIRE(plan.status == 409);
        out["spray_answer_409_spray_changed.json"] = plan.answer.dump(2) + "\n";
    }
    {
        SprayCube                     c;
        const PaintV1::ObjectSnapshot s   = c.snapshot();
        const PaintV1::SprayContext   ctx = spray_context(10);
        std::vector<SprayCell>        cells;
        std::vector<int>              slots;
        for (int f = 3; f <= 10; ++f) {
            slots.push_back(f);
            auto w = weights({});
            w[size_t(f - 3)] = 30;
            for (SprayCell c2 : face_cells(1, 20., 2, double(f), double(f) + 0.15, 4., 4.15, w))
                cells.push_back(c2);
        }
        const PaintV1::SprayPlan plan = plan_and_bake(spray_request(PaintV1::revision(s, palette()), { spray_volume(s, 0, slots, cells, ctx) }), s,
                                                      nullptr, ctx);
        REQUIRE(plan.status == 400);
        out["spray_answer_400_too_many_filaments.json"] = plan.answer.dump(2) + "\n";
    }
    return out;
}

} // namespace

TEST_CASE("paint_spray: /pair advertises paint_v1_spray", "[paint_v1][paint_spray]")
{
    const auto& f = PaintV1::pair_features();
    CHECK(std::find(f.begin(), f.end(), "paint_v1_spray") != f.end());
    CHECK(std::set<std::string>(f.begin(), f.end()).size() == f.size());
}

TEST_CASE("paint_spray: GET gives the PC's field on the tablet's grid, and sending it back is an identity", "[paint_v1][paint_spray][Airbrush]")
{
    SprayCube                                      c;
    const std::shared_ptr<const AB::AirbrushField> field = c.part->airbrush_field;
    AB::BrushSettings                              brush;
    const std::string                              body  = PaintV1::encode_spray(field.get(), brush);
    PaintV1::SprayField                            got;
    std::string                                    error;
    REQUIRE(PaintV1::decode_spray(body, got, error));
    CHECK(got.field_revision == PaintV1::spray_revision(field));
    CHECK(got.field_revision != PaintV1::NO_SPRAY_REVISION);
    CHECK(got.cell_mm == AB::AIRBRUSH_CELL_MM);
    CHECK(got.origin == Vec3d::Zero());
    CHECK(got.slots == std::vector<int> { 2 });
    CHECK_THAT(got.settings.grain_mm, WithinAbs(1.0, 1e-6));
    CHECK(got.settings.seed == 7);
    CHECK(got.settings.nozzle_mm == 0.f);
    CHECK(got.settings.mix_steps == 0);
    REQUIRE(got.cells.size() == field->size());
    CHECK(body.size() == PaintV1::SPRAY_HEADER_BYTES + got.cells.size() * PaintV1::SPRAY_CELL_BYTES);
    for (size_t n = 0; n < got.cells.size(); ++n) {
        const SprayCell& cell = got.cells[n];
        const auto*      pc   = field->find(pc_key(cell));
        REQUIRE(pc != nullptr);
        CHECK(std::equal(pc->w.begin(), pc->w.end(), cell.w.begin()));
        CHECK(cell.cls == 4);
        if (n > 0)
            CHECK(std::tie(got.cells[n - 1].i, got.cells[n - 1].j, got.cells[n - 1].k, got.cells[n - 1].cls) <
                  std::tie(cell.i, cell.j, cell.k, cell.cls));
    }
    // The revision is the field's content: a copy gives the same, any change another.
    CHECK(PaintV1::spray_revision(AB::AirbrushField(*field)) == got.field_revision);

    SECTION("a part without a field: an empty field with what a new PC spray starts with")
    {
        AB::BrushSettings b;
        b.grain_mm  = 1.5f;
        b.seed      = 42;
        b.mix_steps = true;
        const std::string empty = PaintV1::encode_spray(nullptr, b);
        CHECK(empty.size() == PaintV1::SPRAY_HEADER_BYTES);
        PaintV1::SprayField e;
        REQUIRE(PaintV1::decode_spray(empty, e, error));
        CHECK(e.field_revision == PaintV1::NO_SPRAY_REVISION);
        CHECK(e.slots.empty());
        CHECK(e.cells.empty());
        CHECK(e.origin == Vec3d::Zero());
        CHECK_THAT(e.settings.grain_mm, WithinAbs(1.5, 1e-6));
        CHECK(e.settings.seed == 42);
        CHECK(e.settings.mix_steps == AB::AIRBRUSH_DEFAULT_MIX_STEPS);
        CHECK(PaintV1::spray_revision(std::shared_ptr<const AB::AirbrushField>()) == PaintV1::NO_SPRAY_REVISION);
    }
    SECTION("the cells sent back unchanged land in the same PC cells")
    {
        const PaintV1::ObjectSnapshot s    = c.snapshot();
        PaintV1::SprayPlan            plan = PaintV1::plan_spray(spray_request(PaintV1::revision(s, palette()),
                                                                               { spray_volume(s, 0, got.slots, got.cells) }),
                                                                 s, PaintV1::revision(s, palette()), nullptr, spray_context());
        REQUIRE(plan.status == 200);
        REQUIRE(plan.jobs.size() == 1);
        CHECK(PaintV1::spray_revision(*plan.jobs[0].bake.field) == got.field_revision);
    }
    SECTION("by cell centre: a tablet grid off by less than half a cell lands in the same cells, more moves them")
    {
        const PaintV1::ObjectSnapshot s   = c.snapshot();
        const std::string             rev = PaintV1::revision(s, palette());
        const SprayCell               one = got.cells.front();
        for (const double shift : { 0.3, -0.3, 0.6 }) {
            INFO("shift " << shift << " cells");
            PaintV1::SprayVolume v = spray_volume(s, 0, { 2 }, { one });
            v.cells[0].w           = weights({ 17 });
            v.origin               = Vec3d(shift * SPRAY_H, 0., 0.);
            PaintV1::SprayPlan plan = PaintV1::plan_spray(spray_request(rev, { v }), s, rev, nullptr, spray_context());
            REQUIRE(plan.status == 200);
            SprayCell expect = one;
            if (shift > 0.5)
                expect.i += 1;
            const auto* cell = plan.jobs[0].bake.field->find(pc_key(expect));
            REQUIRE(cell != nullptr);
            CHECK(cell->w[0] == 17);
        }
    }
}

TEST_CASE("paint_spray: a spray onto a part's field merges absolute cells by filament and bakes them", "[paint_v1][paint_spray][Airbrush]")
{
    SprayCube                     c;
    const PaintV1::ObjectSnapshot s          = c.snapshot();
    const std::string             rev        = PaintV1::revision(s, palette());
    const auto                    plain_ts   = c.plain->mmu_segmentation_facets.timestamp();
    const PaintV1::SprayRequest   req        = cube_spray_request(s);
    PaintV1::SprayPlan            plan       = plan_and_bake(req, s);
    REQUIRE(plan.status == 200);
    REQUIRE(plan.jobs.size() == 1);
    // Nothing changes before the commit.
    CHECK(c.part->mmu_segmentation_facets.empty());
    const json volumes = PaintV1::commit_spray(*c.object, plan);

    REQUIRE(c.part->airbrush_field);
    const AB::AirbrushField& f = *c.part->airbrush_field;
    CHECK(f.slots() == (std::vector<int> { 2, 3 })); // the PC's slot order; the tablet's (3, 2) was matched by filament
    const std::vector<SprayCell>& sent = req.volumes[0].cells;
    // The wall: filament 3 at 255, which is the PC's slot 1.
    const auto* wall = f.find(pc_key(sent[0]));
    REQUIRE(wall != nullptr);
    CHECK(wall->w[0] == 0);
    CHECK(wall->w[1] == 255);
    // The glazed top cell: absolute, 100 of each, whatever the PC had (200 of filament 2).
    const auto* glazed = f.find(pc_key(sent[sent.size() - 2]));
    REQUIRE(glazed != nullptr);
    CHECK(glazed->w[0] == 100);
    CHECK(glazed->w[1] == 100);
    // The erased cell is gone; a top cell the tablet did not send keeps the PC's weights.
    CHECK(f.find(pc_key(sent.back())) == nullptr);
    const auto* kept = f.find(pc_key(face_cells(2, 20., 4, 6., 6.15, 6., 6.15, {})[0]));
    REQUIRE(kept != nullptr);
    CHECK(kept->w[0] == 200);

    // Baked with the PC's own bake: the wall got filament 3 and the top filament 2, and the field's
    // record owns them.
    CHECK(area_on_face(*c.part, 3, Vec3f::UnitX()) > 0.);
    CHECK(area_on_face(*c.part, 2, Vec3f::UnitZ()) > 0.);
    CHECK(f.record().valid());
    CHECK_FALSE(f.record().owned.empty());
    CHECK(AB::airbrush_paint_in_sync(*c.part));
    // The other part is untouched.
    CHECK(c.plain->mmu_segmentation_facets.timestamp() == plain_ts);
    CHECK_FALSE(c.plain->airbrush_field);

    REQUIRE(volumes.size() == 1);
    CHECK(volumes[0]["index"] == 0);
    CHECK(volumes[0]["field_revision"] == PaintV1::spray_revision(c.part->airbrush_field));
    CHECK(volumes[0]["field_revision"] != req.volumes[0].field_revision);
    CHECK(volumes[0]["slots"] == json::array({ 2, 3 }));
    CHECK(volumes[0]["cells"] == f.size());
    CHECK(volumes[0]["touchups"] == false);
    CHECK(volumes[0]["seed"] == 7);
    CHECK(volumes[0]["bake"]["triangles_owned"].get<size_t>() > 0);
    // The session revision moved.
    CHECK(PaintV1::revision(c.snapshot(), palette()) != rev);
}

TEST_CASE("paint_spray: a spray onto a part without a field makes one, with the tablet's grain and seed", "[paint_v1][paint_spray][Airbrush]")
{
    SprayCube                     c;
    const PaintV1::ObjectSnapshot s   = c.snapshot();
    const std::string             rev = PaintV1::revision(s, palette());
    PaintV1::SprayVolume          v   = spray_volume(s, 1, { 2 }, face_cells(2, 20., 4, 10., 14., 10., 14., weights({ 255 })));
    CHECK(v.field_revision == PaintV1::NO_SPRAY_REVISION);
    v.grain_mm = 1.5f;
    v.seed     = 99;
    PaintV1::SprayPlan plan = plan_and_bake(spray_request(rev, { v }), s);
    REQUIRE(plan.status == 200);
    const json volumes = PaintV1::commit_spray(*c.object, plan);

    REQUIRE(c.plain->airbrush_field);
    CHECK(c.plain->airbrush_field->slots() == std::vector<int> { 2 });
    CHECK(c.plain->airbrush_field->origin() == Vec3d::Zero());
    CHECK(c.plain->airbrush_field->size() == v.cells.size());
    AB::AirbrushBakeParams params;
    REQUIRE(AB::AirbrushBakeParams::from_string(c.plain->airbrush_field->bake_params(), params));
    CHECK_THAT(params.grain_mm, WithinAbs(1.5, 1e-6));
    CHECK(params.seed == 99);
    CHECK(params.base_filament == 1);
    CHECK(area_on_face(*c.plain, 2, Vec3f::UnitZ()) > 0.);
    CHECK(volumes[0]["index"] == 1);
    CHECK_THAT(volumes[0]["grain_mm"].get<double>(), WithinAbs(1.5, 1e-6));
    CHECK(volumes[0]["seed"] == 99);
    // The GET now reports it.
    PaintV1::SprayField got;
    std::string         error;
    REQUIRE(PaintV1::decode_spray(PaintV1::encode_spray(c.plain->airbrush_field.get(), AB::BrushSettings()), got, error));
    CHECK(got.field_revision == volumes[0]["field_revision"].get<std::string>());
    CHECK(got.cells.size() == v.cells.size());

    SECTION("no cells on a part without a field is nothing to do")
    {
        SprayCube                     d;
        const PaintV1::ObjectSnapshot ds   = d.snapshot();
        PaintV1::SprayPlan            none = plan_and_bake(spray_request(PaintV1::revision(ds, palette()), { spray_volume(ds, 1, {}, {}) }), ds);
        REQUIRE(none.status == 200);
        CHECK(none.jobs.empty());
    }
    SECTION("a new seed alone re-bakes a part that has a field (Reroll)")
    {
        SprayCube                     d;
        const PaintV1::ObjectSnapshot ds = d.snapshot();
        PaintV1::SprayVolume          rv = spray_volume(ds, 0, {}, {});
        rv.seed                          = 1234;
        PaintV1::SprayPlan reroll        = plan_and_bake(spray_request(PaintV1::revision(ds, palette()), { rv }), ds);
        REQUIRE(reroll.status == 200);
        REQUIRE(reroll.jobs.size() == 1);
        CHECK_FALSE(reroll.jobs[0].bake.new_strokes);
        PaintV1::commit_spray(*d.object, reroll);
        REQUIRE(AB::AirbrushBakeParams::from_string(d.part->airbrush_field->bake_params(), params));
        CHECK(params.seed == 1234);
    }
}

TEST_CASE("paint_spray: 409 spray_changed when the PC's field changed since the tablet read it", "[paint_v1][paint_spray][Airbrush]")
{
    SprayCube                     c;
    const PaintV1::ObjectSnapshot then = c.snapshot();
    const PaintV1::SprayRequest   req  = cube_spray_request(then);

    SECTION("the PC sprayed: refused, naming the PC's field revision; nothing changes")
    {
        auto f = std::make_shared<AB::AirbrushField>(*c.part->airbrush_field);
        f->set_cell(pc_key(face_cells(2, 20., 4, 12., 12.2, 12., 12.2, {})[0]), weights({ 255 }));
        c.part->airbrush_field = f;
        const std::shared_ptr<const AB::AirbrushField> pc = c.part->airbrush_field;
        const PaintV1::ObjectSnapshot                  now  = c.snapshot();
        PaintV1::SprayPlan                             plan = plan_and_bake(req, now);
        REQUIRE(plan.status == 409);
        CHECK(plan.answer["code"] == "spray_changed");
        CHECK(plan.answer["volume"] == 0);
        CHECK(plan.answer["field_revision"] == PaintV1::spray_revision(pc));
        CHECK(plan.answer["revision"] == PaintV1::revision(now, palette()));
        CHECK(plan.jobs.empty());
        CHECK(PaintV1::commit_spray(*c.object, plan).empty());
        CHECK(c.part->airbrush_field == pc);
        CHECK(c.part->mmu_segmentation_facets.empty());
    }
    SECTION("the PC re-rolled the seed: the field changed too")
    {
        auto f = std::make_shared<AB::AirbrushField>(*c.part->airbrush_field);
        f->set_bake_params(ab_params(8).to_string());
        c.part->airbrush_field = f;
        CHECK(plan_and_bake(req, c.snapshot()).status == 409);
    }
    SECTION("the PC only painted with the brush: not a conflict, the paint is kept")
    {
        TriangleSelector sel(c.part->mesh());
        const int        side = cube_facet(c.part->mesh().its, -Vec3f::UnitX(), Vec3f(0.f, 10.f, 10.f));
        REQUIRE(side >= 0);
        sel.set_facet(side, EnforcerBlockerType::Extruder3);
        c.part->mmu_segmentation_facets.set(sel);
        const PaintV1::ObjectSnapshot now = c.snapshot();
        CHECK(PaintV1::revision(now, palette()) != req.revision);
        PaintV1::SprayPlan plan = plan_and_bake(req, now);
        REQUIRE(plan.status == 200);
        PaintV1::commit_spray(*c.object, plan);
        CHECK(ab_fully(*c.part, 3, side));
    }
    SECTION("the mesh changed: 409 mesh_changed")
    {
        PaintV1::SprayRequest bad = req;
        bad.volumes[0].triangles += 1;
        PaintV1::SprayPlan plan = plan_and_bake(bad, then);
        REQUIRE(plan.status == 409);
        CHECK(plan.answer["code"] == "mesh_changed");
    }
}

TEST_CASE("paint_spray: a 9th filament on a part is refused with the desktop's wording", "[paint_v1][paint_spray][Airbrush]")
{
    SprayCube                                      c;
    const std::shared_ptr<const AB::AirbrushField> field = c.part->airbrush_field; // slot: filament 2
    const PaintV1::ObjectSnapshot                  s     = c.snapshot();
    const std::string                              rev   = PaintV1::revision(s, palette());
    const PaintV1::SprayContext                    ctx   = spray_context(11);
    // Filaments first..last, one cell each on the -Y wall.
    auto volume = [&](int first, int last, int unused_extra) {
        std::vector<int>       slots;
        std::vector<SprayCell> cells;
        for (int f = first; f <= last; ++f) {
            slots.push_back(f);
            auto w = weights({});
            w[size_t(f - first)] = 30;
            for (const SprayCell& cell : face_cells(1, 0., 3, double(f), double(f) + 0.15, 4., 4.15, w))
                cells.push_back(cell);
        }
        if (unused_extra > 0)
            slots.push_back(unused_extra); // listed, but no cell uses it
        return spray_volume(s, 0, slots, cells, ctx);
    };
    const PaintV1::SprayPlan nine = plan_and_bake(spray_request(rev, { volume(3, 10, 0) }), s, nullptr, ctx);
    REQUIRE(nine.status == 400);
    CHECK(nine.answer["code"] == "too_many_filaments");
    CHECK(nine.answer["volume"] == 0);
    CHECK(nine.answer["error"] == "The airbrush sprays at most 8 different filaments per part. Erase one of them first, or pick a filament "
                                  "this part already uses.");
    CHECK(c.part->airbrush_field == field);

    // Eight in all is fine, and a slot the tablet lists without weight does not count.
    CHECK(plan_and_bake(spray_request(rev, { volume(3, 9, 0) }), s, nullptr, ctx).status == 200);
    CHECK(plan_and_bake(spray_request(rev, { volume(3, 9, 10) }), s, nullptr, ctx).status == 200);
    // A filament the project lacks.
    const PaintV1::SprayPlan lacks = plan_and_bake(spray_request(rev, { volume(3, 4, 0) }), s, nullptr, spray_context(3));
    REQUIRE(lacks.status == 400);
    CHECK(lacks.answer["error"] == "filament 4 is not in the project (it has 3)");
}

TEST_CASE("paint_spray: the tablet's brush edits go first and become touch-ups the spray keeps", "[paint_v1][paint_spray][Airbrush]")
{
    SprayedObject                 o;
    ModelVolume&                  vol = *o.sprayed;
    const PaintV1::ObjectSnapshot s   = o.snapshot();
    const std::string             rev = PaintV1::revision(s, palette());
    const PaintV1::PaintByVolume  base = PaintV1::paint_by_volume(s);

    // The brush: t_in (under the PC's spray) to filament 3; the plain part's triangle 0 to filament 3.
    PaintV1::SprayRequest req;
    req.revision  = rev;
    req.has_apply = true;
    req.apply     = ab_request(s, rev, 0, { { o.t_in, { 3 } } });
    {
        PaintV1::ApplyRequest plain = ab_request(s, rev, 1, { { 0, { 3 } } });
        req.apply.volumes.push_back(plain.volumes[0]);
    }
    // The spray: filament 2 on a patch of the top far from the PC's spray (the box may be centred).
    const BoundingBoxf3 bb  = bounding_box(vol.mesh().its);
    const Vec3d         o_t = bb.min;
    std::vector<SprayCell> cells;
    for (SprayCell cell : face_cells(2, bb.max.z(), 4, o_t.x() + 2., o_t.x() + 4., o_t.y() + 15., o_t.y() + 17., weights({ 255 })))
        cells.push_back(cell);
    req.volumes.push_back(spray_volume(s, 0, { 2 }, cells));

    PaintV1::SprayPlan plan = plan_and_bake(req, s, &base);
    REQUIRE(plan.status == 200);
    CHECK(plan.apply.triangles == 2);
    const json volumes = PaintV1::commit_spray(*o.object, plan);

    // The brush edit under the spray is kept as a touch-up; the new patch is sprayed.
    CHECK(ab_fully(vol, 3, o.t_in));
    CHECK(AB::airbrush_has_touchups(vol));
    CHECK(volumes[0]["touchups"] == true);
    CHECK(volumes[0]["bake"]["triangles_touched_up"].get<size_t>() >= 1);
    CHECK(ab_area(vol, 2, ab_top_facet(vol.mesh().its, 3.3f, 16.6f)) > 0.);
    // The plain part got its brush edit, and no field.
    CHECK(ab_fully(*o.plain, 3, 0));
    CHECK_FALSE(o.plain->airbrush_field);

    SECTION("the PC's next spray keeps the tablet's touch-up")
    {
        REQUIRE(ab_respray(vol, 0, 15.f, 4.f, 2.f).status == AB::BakeJobResult::Status::Ok);
        CHECK(ab_fully(vol, 3, o.t_in));
    }
    SECTION("a brush diff against a revision the session never served is refused as apply refuses it")
    {
        PaintV1::SprayRequest stale = req;
        stale.apply.revision        = "0123456789abcdef";
        stale.revision              = "0123456789abcdef";
        const PaintV1::SprayPlan r  = plan_and_bake(stale, o.snapshot(), nullptr);
        REQUIRE(r.status == 409);
        CHECK(r.answer["code"] == "paint_changed");
    }
}

TEST_CASE("paint_spray: the whole send - brush edits, field and baked paint - is written by one commit (one undo step)", "[paint_v1][paint_spray][Airbrush]")
{
    SprayCube                     c;
    const PaintV1::ObjectSnapshot s   = c.snapshot();
    const std::string             rev = PaintV1::revision(s, palette());
    PaintV1::SprayRequest         req = cube_spray_request(s);
    req.has_apply                     = true;
    req.apply                         = ab_request(s, rev, 1, { { 0, { 3 } } });
    const std::shared_ptr<const AB::AirbrushField> field_before = c.part->airbrush_field;
    const auto part_ts  = c.part->mmu_segmentation_facets.timestamp();
    const auto plain_ts = c.plain->mmu_segmentation_facets.timestamp();
    const auto part_paint_before  = c.part->mmu_segmentation_facets.get_data();
    const auto plain_paint_before = c.plain->mmu_segmentation_facets.get_data();

    // Planning and baking (off the GUI thread) change nothing in the model.
    PaintV1::SprayPlan plan = plan_and_bake(req, s);
    REQUIRE(plan.status == 200);
    CHECK(c.part->airbrush_field == field_before);
    CHECK(c.part->mmu_segmentation_facets.timestamp() == part_ts);
    CHECK(c.plain->mmu_segmentation_facets.timestamp() == plain_ts);

    // The one commit the GUI thread makes under its one "Spray from tablet" snapshot writes all of it.
    CHECK(std::string(PaintV1::SPRAY_UNDO_LABEL) == "Spray from tablet");
    PaintV1::commit_spray(*c.object, plan);
    CHECK(c.part->airbrush_field != field_before);
    CHECK(c.part->mmu_segmentation_facets.timestamp() != part_ts);
    CHECK(ab_fully(*c.plain, 3, 0));
    CHECK(PaintV1::revision(c.snapshot(), palette()) != rev);

    // Undo puts back that snapshot: the field pointer and both parts' paint. The object is then exactly
    // what the tablet read.
    c.part->airbrush_field = field_before;
    c.part->mmu_segmentation_facets.set_data(TriangleSelector::TriangleSplittingData(part_paint_before));
    c.plain->mmu_segmentation_facets.set_data(TriangleSelector::TriangleSplittingData(plain_paint_before));
    CHECK(PaintV1::revision(c.snapshot(), palette()) == rev);
}

TEST_CASE("paint_spray: the session revision moves after a PC spray, even one that leaves the paint", "[paint_v1][paint_spray][Airbrush]")
{
    SprayCube         c;
    const std::string r0 = PaintV1::revision(c.snapshot(), palette());
    auto              f  = std::make_shared<AB::AirbrushField>(*c.part->airbrush_field);
    f->set_cell(pc_key(face_cells(2, 20., 4, 12., 12.2, 12., 12.2, {})[0]), weights({ 255 }));
    c.part->airbrush_field = f;
    const std::string r1   = PaintV1::revision(c.snapshot(), palette());
    CHECK(r1 != r0);
    auto g = std::make_shared<AB::AirbrushField>(*f);
    g->set_bake_params(ab_params(9).to_string()); // Reroll on the PC
    c.part->airbrush_field = g;
    const std::string r2   = PaintV1::revision(c.snapshot(), palette());
    CHECK(r2 != r1);
    // The same content again gives the same revision (a new pointer is not a change).
    c.part->airbrush_field = std::make_shared<AB::AirbrushField>(*g);
    CHECK(PaintV1::revision(c.snapshot(), palette()) == r2);
    // A part without a field hashes as before paint_v1_spray: dropping the field changes only that line.
    c.part->airbrush_field.reset();
    SprayCube bare;
    bare.part->airbrush_field.reset();
    CHECK(PaintV1::revision(c.snapshot(), palette()) == PaintV1::revision(bare.snapshot(), palette()));

    SECTION("a real PC spray (the gizmo's bake job and commit) moves it too")
    {
        SprayedObject     o;
        const std::string before = PaintV1::revision(o.snapshot(), palette());
        REQUIRE(ab_respray(*o.sprayed, 1, 4.f, 4.f, 1.5f).status == AB::BakeJobResult::Status::Ok);
        CHECK(PaintV1::revision(o.snapshot(), palette()) != before);
    }
}

TEST_CASE("paint_spray: bad bodies are refused", "[paint_v1][paint_spray]")
{
    SprayCube                     c;
    const PaintV1::ObjectSnapshot s    = c.snapshot();
    const PaintV1::SprayRequest   good = cube_spray_request(s);
    const std::string             body = PaintV1::encode_spray_request(good);
    PaintV1::SprayRequest         back;
    std::string                   error;
    REQUIRE(PaintV1::decode_spray_request(body, back, error));
    REQUIRE(back.volumes.size() == 1);
    CHECK(back.volumes[0].slots == good.volumes[0].slots);
    CHECK(back.volumes[0].cells.size() == good.volumes[0].cells.size());
    CHECK(back.volumes[0].field_revision == good.volumes[0].field_revision);
    CHECK(body.size() == 4 + 16 + 4 + 4 + PaintV1::SPRAY_VOLUME_HEADER_BYTES + good.volumes[0].cells.size() * PaintV1::SPRAY_CELL_BYTES);

    auto refused = [&](const PaintV1::SprayRequest& r, const std::string& what) {
        INFO(what);
        CHECK_FALSE(PaintV1::decode_spray_request(PaintV1::encode_spray_request(r), back, error));
        INFO(error);
        CHECK_FALSE(error.empty());
    };
    CHECK_FALSE(PaintV1::decode_spray_request("", back, error));
    CHECK_FALSE(PaintV1::decode_spray_request("PSS2" + body.substr(4), back, error));
    CHECK_FALSE(PaintV1::decode_spray_request(body.substr(0, body.size() - 1), back, error));
    CHECK_FALSE(PaintV1::decode_spray_request(body + "x", back, error));
    { auto r = good; r.volumes[0].cells[0].cls = 6; refused(r, "class 6"); }
    { auto r = good; r.volumes[0].cells[0].w = weights({ 200, 100 }); refused(r, "weights over 255"); }
    { auto r = good; r.volumes[0].cells[0].w[2] = 1; refused(r, "weight on an unused slot"); }
    { auto r = good; r.volumes[0].cells.push_back(r.volumes[0].cells[0]); refused(r, "a cell twice"); }
    { auto r = good; r.volumes.push_back(r.volumes[0]); refused(r, "a volume twice"); }
    { auto r = good; r.volumes[0].slots = { 3, 3 }; refused(r, "a filament twice"); }
    { auto r = good; r.volumes[0].slots = { 0, 2 }; refused(r, "filament 0"); }
    { auto r = good; r.volumes[0].grain_mm = 5.f; refused(r, "grain 5"); }
    { auto r = good; r.volumes[0].seed = 1000000; refused(r, "seed past 999999"); }
    { auto r = good; r.volumes.clear(); refused(r, "nothing to spray"); }
    {
        auto r = good;
        r.has_apply = true;
        r.apply     = ab_request(s, good.revision, 1, { { 0, { 3 } } });
        r.apply.volumes[0].trees[0].second.clear();
        refused(r, "a bad PSA1");
    }
    // The PC's own checks: the grid's cell size, a cell outside it.
    {
        auto r = good;
        r.volumes[0].cell_mm = 0.2f;
        REQUIRE(PaintV1::decode_spray_request(PaintV1::encode_spray_request(r), back, error));
        CHECK(PaintV1::plan_spray(back, s, good.revision, nullptr, spray_context()).status == 400);
        r = good;
        r.volumes[0].cells[0].i = 1 << 20;
        REQUIRE(PaintV1::decode_spray_request(PaintV1::encode_spray_request(r), back, error));
        CHECK(PaintV1::plan_spray(back, s, good.revision, nullptr, spray_context()).status == 400);
    }
}

TEST_CASE("paint_spray: the contract fixtures", "[paint_v1][paint_spray]")
{
    for (const auto& [name, data] : spray_fixtures()) {
        INFO(name);
        if (name.size() > 5 && name.substr(name.size() - 5) == ".json")
            require_same(spray_answer_shape(json::parse(data)), spray_answer_shape(json::parse(read_file(name))));
        else
            CHECK(read_file(name) == data);
    }
}

// Hidden: writes the fixtures above into tests/slic3rutils/paint_v1 (run it alone, then commit them).
TEST_CASE("paint_spray: write the contract fixtures", "[.paint_spray_write]")
{
    for (const auto& [name, data] : spray_fixtures())
        write_file(name, data);
}
