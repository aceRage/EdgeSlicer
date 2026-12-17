// Airbrush: edits made with other tools (fill, smart fill, brush, eraser) after a bake survive the
// next bake (fix/airbrush-keep-touchups). The bake diffs the paint against what the airbrush itself
// wrote last time (BakeRecord::baked) and keeps every leaf that differs, unless the new spray changed
// there (newest wins). See TouchUps in AirbrushBake.hpp.

#include <catch2/catch.hpp>

#include "libslic3r/Airbrush/AirbrushBake.hpp"
#include "libslic3r/Airbrush/AirbrushField.hpp"
#include "libslic3r/Airbrush/AirbrushSession.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <map>
#include <memory>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Airbrush;
using Catch::Matchers::WithinAbs;

namespace {

// A closed box whose faces are regular grids of `step` (shared vertices).
indexed_triangle_set tu_box(double sx, double sy, double sz, double step)
{
    indexed_triangle_set                    its;
    std::map<std::array<long long, 3>, int> vmap;
    auto vert = [&](const Vec3d &p) {
        const std::array<long long, 3> k = { std::llround(p.x() * 1e4), std::llround(p.y() * 1e4), std::llround(p.z() * 1e4) };
        auto it = vmap.find(k);
        if (it != vmap.end())
            return it->second;
        its.vertices.emplace_back(p.cast<float>());
        const int idx = int(its.vertices.size()) - 1;
        vmap.emplace(k, idx);
        return idx;
    };
    auto tri = [&](int a, int b, int c, const Vec3d &out) {
        const Vec3d pa = its.vertices[a].cast<double>(), pb = its.vertices[b].cast<double>(), pc = its.vertices[c].cast<double>();
        if ((pb - pa).cross(pc - pa).dot(out) < 0.)
            std::swap(b, c);
        its.indices.emplace_back(a, b, c);
    };
    auto grid = [&](const Vec3d &O, const Vec3d &U, const Vec3d &V, int nu, int nv, const Vec3d &out) {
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

// One 20 x 20 x 10 box part on filament 1.
struct TuPart
{
    Model        model;
    ModelObject *obj = nullptr;
    ModelVolume *vol = nullptr;
    explicit TuPart(double step = 1.)
    {
        obj = model.add_object();
        obj->config.set("extruder", 1);
        vol = obj->add_volume(TriangleMesh(tu_box(20, 20, 10, step)));
        obj->add_instance();
    }
    const indexed_triangle_set &its() const { return vol->mesh().its; }
};

// A point on the top face, (x, y) from the box's corner (add_volume() may centre the mesh).
Vec3f top_point(const indexed_triangle_set &its, float x, float y)
{
    const BoundingBoxf3 bb = bounding_box(its);
    return Vec3f(float(bb.min.x()) + x, float(bb.min.y()) + y, float(bb.max.z()));
}

// The facet of the top face whose centroid is nearest (x, y) (from the box's corner).
int top_facet(const indexed_triangle_set &its, float x, float y)
{
    const Vec3f p    = top_point(its, x, y);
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

double facet_area(const indexed_triangle_set &its, int f)
{
    const Vec3f a = its.vertices[its.indices[f][0]], b = its.vertices[its.indices[f][1]], c = its.vertices[its.indices[f][2]];
    return 0.5 * double((b - a).cross(c - a).norm());
}

// Painted area of `state` on facet `facet`.
double area_of(const ModelVolume &vol, const TriangleSelector::TriangleSplittingData &paint, int state, int facet)
{
    TriangleSelector sel(vol.mesh());
    sel.deserialize(paint, true);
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
double total_area_of(const ModelVolume &vol, int state)
{
    TriangleSelector sel(vol.mesh());
    sel.deserialize(vol.mmu_segmentation_facets.get_data(), true);
    const indexed_triangle_set f = sel.get_facets_strict(EnforcerBlockerType(state));
    double                     a = 0.;
    for (const auto &t : f.indices) {
        const Vec3f p = f.vertices[t[0]], q = f.vertices[t[1]], r = f.vertices[t[2]];
        a += 0.5 * double((q - p).cross(r - p).norm());
    }
    return a;
}

// Spray slot `slot` of the volume's field (created with filaments 2 and 3) at (x, y) on the top.
void spray(ModelVolume &vol, int slot, float x, float y, float radius, float flow)
{
    auto f = vol.airbrush_field ? std::make_shared<AirbrushField>(*vol.airbrush_field) : std::make_shared<AirbrushField>();
    if (f->slots().empty()) {
        f->add_slot(2);
        f->add_slot(3);
    }
    AirbrushSurface surface(vol.mesh().its);
    StrokeParams    sp;
    sp.slot = slot;
    f->begin_stroke(sp);
    Dab d;
    d.center   = top_point(vol.mesh().its, x, y);
    d.radius   = radius;
    d.hardness = 1.f;
    d.flow     = flow;
    d.normal   = Vec3f(0.f, 0.f, 1.f);
    f->dab(surface, d);
    f->end_stroke();
    vol.airbrush_field = f;
}

// Another tool on the volume's paint: whole facets set to `state` (a bucket fill of those triangles).
void fill_facets(ModelVolume &vol, const std::vector<int> &facets, EnforcerBlockerType state)
{
    TriangleSelector sel(vol.mesh());
    sel.deserialize(vol.mmu_segmentation_facets.get_data(), true);
    for (int f : facets)
        sel.set_facet(f, state);
    vol.mmu_segmentation_facets.set(sel);
}

AirbrushBakeParams tu_params()
{
    AirbrushBakeParams bp;
    bp.base_filament = 1;
    bp.seed          = 7;
    bp.mix_steps     = 0;
    return bp;
}

bool fully(const ModelVolume &vol, int state, int facet)
{
    return std::abs(area_of(vol, vol.mmu_segmentation_facets.get_data(), state, facet) - facet_area(vol.mesh().its, facet)) < 1e-6;
}

} // namespace

TEST_CASE("Airbrush touch-ups: other tools' edits survive the next bake", "[Airbrush][AirbrushTouchups]")
{
    TuPart       part;
    ModelVolume &vol = *part.vol;
    const auto   bp  = tu_params();

    // Spray filament 2 across the middle of the top, bake.
    spray(vol, 0, 10.f, 10.f, 4.f, 1.f);
    REQUIRE(airbrush_bake_volume(vol, bp));
    REQUIRE(airbrush_paint_in_sync(vol));
    REQUIRE(vol.airbrush_field->record().baked_known);
    CHECK_FALSE(airbrush_has_touchups(vol));
    const TriangleSelector::TriangleSplittingData first = vol.mmu_segmentation_facets.get_data();

    const auto &owned  = vol.airbrush_field->record().owned;
    const int   filled = top_facet(part.its(), 10.3f, 10.6f);   // under the spray: bucket-filled with 5
    const int   erased = top_facet(part.its(), 9.3f, 9.6f);     // under the spray: erased with the brush
    const int   remote    = top_facet(part.its(), 2.3f, 17.6f);    // nowhere near the spray: filled with 5
    REQUIRE(std::binary_search(owned.begin(), owned.end(), filled));
    REQUIRE(std::binary_search(owned.begin(), owned.end(), erased));
    REQUIRE_FALSE(std::binary_search(owned.begin(), owned.end(), remote));
    REQUIRE(area_of(vol, first, 2, filled) > 0.);

    SECTION("a no-touch-up bake is the same as before the fix")
    {
        // Keep (the default) and Overwrite (the old re-bake) agree when nothing was edited.
        auto copy = std::make_shared<AirbrushField>(*vol.airbrush_field);
        REQUIRE(airbrush_bake_volume(vol, bp, {}, nullptr, OnForeignPaintEdit::Overwrite));
        const auto over = vol.mmu_segmentation_facets.get_data();
        vol.airbrush_field = copy;
        vol.mmu_segmentation_facets.set_data(TriangleSelector::TriangleSplittingData(first));
        AirbrushBakeStats st;
        REQUIRE(airbrush_bake_volume(vol, bp, {}, &st));
        CHECK(vol.mmu_segmentation_facets.get_data() == over);
        CHECK(vol.mmu_segmentation_facets.get_data() == first);
        CHECK(st.triangles_touched_up == 0);
    }

    fill_facets(vol, { filled, remote }, EnforcerBlockerType::Extruder5);
    fill_facets(vol, { erased }, EnforcerBlockerType::NONE);
    REQUIRE(fully(vol, 5, filled));
    CHECK_FALSE(airbrush_paint_in_sync(vol));
    CHECK(airbrush_has_touchups(vol));

    SECTION("undoing the touch-up leaves nothing to keep")
    {
        vol.mmu_segmentation_facets.set_data(TriangleSelector::TriangleSplittingData(first));
        CHECK_FALSE(airbrush_has_touchups(vol));
        REQUIRE(airbrush_bake_volume(vol, bp));
        CHECK(vol.mmu_segmentation_facets.get_data() == first);
    }

    SECTION("more spray elsewhere: the touch-ups stay, the new spray applies")
    {
        spray(vol, 0, 15.f, 4.f, 2.5f, 1.f);
        AirbrushBakeStats st;
        REQUIRE(airbrush_bake_volume(vol, bp, {}, &st));
        CHECK(st.triangles_touched_up == 2);   // filled + erased; `remote` is not the airbrush's
        CHECK(st.leaves_kept > 0);
        CHECK(fully(vol, 5, filled));
        CHECK(fully(vol, 5, remote));
        CHECK(area_of(vol, vol.mmu_segmentation_facets.get_data(), 2, erased) == 0.);
        CHECK(area_of(vol, vol.mmu_segmentation_facets.get_data(), 5, erased) == 0.);
        const int fresh = top_facet(part.its(), 15.3f, 4.6f);
        CHECK(area_of(vol, vol.mmu_segmentation_facets.get_data(), 2, fresh) > 0.);
        CHECK(airbrush_paint_in_sync(vol));
        CHECK(airbrush_has_touchups(vol));

        // The reference stays the airbrush's own result: a third bake keeps them again, unchanged.
        const auto second = vol.mmu_segmentation_facets.get_data();
        REQUIRE(airbrush_bake_volume(vol, bp));
        CHECK(vol.mmu_segmentation_facets.get_data() == second);
        CHECK(fully(vol, 5, filled));
    }

    SECTION("new spray over a touch-up goes on top of it (newest wins)")
    {
        // Filament 3 over the filled facet: the spray changes there, so it paints on the fill.
        spray(vol, 1, 10.3f, 10.6f, 1.5f, 1.f);
        // (a bake that carries new strokes, as the gizmo's job after a stroke)
        REQUIRE(airbrush_bake_volume(vol, bp, {}, nullptr, OnForeignPaintEdit::Keep, true));
        const auto now = vol.mmu_segmentation_facets.get_data();
        CHECK(area_of(vol, now, 3, filled) > 0.);
        // ... and the remote fill, which the new spray did not reach, is untouched.
        CHECK(fully(vol, 5, remote));
    }

    SECTION("Reset to spray replaces the touch-ups on the airbrushed areas only")
    {
        REQUIRE(airbrush_bake_volume(vol, bp, {}, nullptr, OnForeignPaintEdit::Overwrite));
        CHECK(area_of(vol, vol.mmu_segmentation_facets.get_data(), 5, filled) == 0.);
        CHECK(area_of(vol, vol.mmu_segmentation_facets.get_data(), 2, filled) > 0.);
        CHECK(area_of(vol, vol.mmu_segmentation_facets.get_data(), 2, erased) > 0.);
        CHECK(fully(vol, 5, remote));
        CHECK_FALSE(airbrush_has_touchups(vol));
    }

    SECTION("Refuse still refuses")
    {
        CHECK_FALSE(airbrush_bake_volume(vol, bp, {}, nullptr, OnForeignPaintEdit::Refuse));
    }

    SECTION("the bake job keeps them too, and a legacy record needs the committed field")
    {
        BakeJob job;
        job.mesh    = vol.mesh_ptr();
        job.field   = std::make_shared<const AirbrushField>(*vol.airbrush_field);
        job.current = vol.mmu_segmentation_facets.get_data();
        job.params  = bp;
        const BakeJobResult r = run_bake_job(job);
        REQUIRE(r.status == BakeJobResult::Status::Ok);
        commit_bake(vol, r);
        CHECK(fully(vol, 5, filled));
        CHECK(r.stats.triangles_touched_up == 2);

        // A record from before `baked` existed: the job cannot tell the edits from the spray...
        auto legacy = std::make_shared<AirbrushField>(*vol.airbrush_field);
        legacy->record().baked       = {};
        legacy->record().baked_known = false;
        vol.airbrush_field           = legacy;
        vol.mmu_segmentation_facets.set_data(TriangleSelector::TriangleSplittingData(first));
        // (the last bake made again from the legacy field reproduces `first`)
        fill_facets(vol, { filled }, EnforcerBlockerType::Extruder5);
        legacy->record().paint_hash = paint_hash(first);
        BakeJob lj;
        lj.mesh    = vol.mesh_ptr();
        lj.field   = legacy;
        lj.current = vol.mmu_segmentation_facets.get_data();
        lj.params  = bp;
        CHECK(run_bake_job(lj).status == BakeJobResult::Status::ForeignEdit);
        // ... unless it has the field as committed, which bakes the last result again to diff against.
        lj.committed = legacy;
        const BakeJobResult lr = run_bake_job(lj);
        REQUIRE(lr.status == BakeJobResult::Status::Ok);
        CHECK(lr.field->record().baked_known);
        commit_bake(vol, lr);
        CHECK(fully(vol, 5, filled));
    }
}

TEST_CASE("Airbrush touch-ups: blob, undo archive and remap", "[Airbrush][AirbrushTouchups]")
{
    TuPart       part;
    ModelVolume &vol = *part.vol;
    const auto   bp  = tu_params();
    spray(vol, 0, 10.f, 10.f, 4.f, 1.f);
    REQUIRE(airbrush_bake_volume(vol, bp));
    const int filled = top_facet(part.its(), 10.3f, 10.6f);
    REQUIRE(filled >= 0);
    REQUIRE(std::binary_search(vol.airbrush_field->record().owned.begin(), vol.airbrush_field->record().owned.end(), filled));
    fill_facets(vol, { filled }, EnforcerBlockerType::Extruder5);

    SECTION("the record's baked paint survives the blob (3MF and undo stack)")
    {
        const std::string blob = vol.airbrush_field->to_blob();
        auto              back = AirbrushField::from_blob(blob);
        REQUIRE(back);
        CHECK(*back == *vol.airbrush_field);
        CHECK(back->record().baked_known);
        CHECK(back->record().baked == vol.airbrush_field->record().baked);
        CHECK(back->to_blob() == blob);
        vol.airbrush_field = back;
        REQUIRE(airbrush_bake_volume(vol, bp));
        CHECK(fully(vol, 5, filled));

        // A legacy record writes no trailer and reads back as legacy; a fill recipe still round trips.
        auto legacy = std::make_shared<AirbrushField>(*back);
        legacy->record().baked_known = false;
        legacy->record().baked       = {};
        auto lb = AirbrushField::from_blob(legacy->to_blob());
        REQUIRE(lb);
        CHECK_FALSE(lb->record().baked_known);
        auto with_recipe = std::make_shared<AirbrushField>(*back);
        with_recipe->set_fill_recipe("kind=linear");
        auto rb = AirbrushField::from_blob(with_recipe->to_blob());
        REQUIRE(rb);
        CHECK(rb->fill_recipe() == "kind=linear");
        CHECK(rb->record().baked_known);
        // A blob cut inside the trailer loses only the touch-up reference.
        const std::string cut = blob.substr(0, blob.size() - 3);
        auto              cb  = AirbrushField::from_blob(cut);
        REQUIRE(cb);
        CHECK_FALSE(cb->record().baked_known);
    }

    SECTION("a filament remap moves the reference with the paint")
    {
        AirbrushBakeStats st0;
        {
            ModelVolume &v = vol;
            auto keep = v.airbrush_field;
            auto paint = v.mmu_segmentation_facets.get_data();
            REQUIRE(airbrush_bake_volume(v, bp, {}, &st0));
            v.airbrush_field = keep;
            v.mmu_segmentation_facets.set_data(std::move(paint));
        }
        EnforcerBlockerStateMap map;
        for (size_t i = 0; i < map.size(); ++i)
            map[i] = EnforcerBlockerType(i);
        map[2] = EnforcerBlockerType::Extruder3;
        map[3] = EnforcerBlockerType::Extruder2;
        TriangleSelector sel(vol.mesh());
        sel.deserialize(vol.mmu_segmentation_facets.get_data(), true);
        sel.remap_triangle_state(map);
        vol.mmu_segmentation_facets.set(sel);
        auto f = airbrush_remap_field(*vol.airbrush_field, vol.mesh(), map, vol.mmu_segmentation_facets.get_data());
        REQUIRE(f);
        vol.airbrush_field = f;
        AirbrushBakeStats st;
        REQUIRE(airbrush_bake_volume(vol, bp, {}, &st));
        CHECK(st.triangles_touched_up == st0.triangles_touched_up);
        CHECK(fully(vol, 5, filled));
        CHECK(total_area_of(vol, 2) == 0.);   // the spray is filament 3 now
        CHECK(total_area_of(vol, 3) > 0.);
    }

    SECTION("mesh edits carry the touch-ups: scale and replace")
    {
        vol.scale_geometry_after_creation(Vec3f(1.5f, 1.5f, 1.5f));
        REQUIRE(vol.airbrush_field);
        CHECK(fully(vol, 5, filled));
        const indexed_triangle_set old_its   = vol.mesh().its;
        const auto                 old_paint = vol.mmu_segmentation_facets.get_data();
        REQUIRE(airbrush_after_mesh_replaced(vol, old_its, old_paint));
        CHECK(fully(vol, 5, filled));
    }
}

// A brush stroke of the plain painting tool: a circle of `radius` at (x, y) on the top.
void brush(ModelVolume &vol, float x, float y, float radius, EnforcerBlockerType state)
{
    TriangleSelector sel(vol.mesh());
    sel.deserialize(vol.mmu_segmentation_facets.get_data(), true);
    const Vec3f c = top_point(vol.mesh().its, x, y);
    const int   f = top_facet(vol.mesh().its, x, y);
    REQUIRE(f >= 0);
    sel.select_patch(f,
                     TriangleSelector::SinglePointCursor::cursor_factory(c, c + Vec3f(0.f, 0.f, 100.f), radius,
                                                                         TriangleSelector::CursorType::CIRCLE, Transform3d::Identity(),
                                                                         TriangleSelector::ClippingPlane()),
                     state, Transform3d::Identity(), true);
    vol.mmu_segmentation_facets.set(sel);
}

TEST_CASE("Airbrush touch-ups: speckled spray, fine brush touch-ups, re-bakes without new strokes", "[Airbrush][AirbrushTouchups]")
{
    TuPart       part;
    ModelVolume &vol = *part.vol;
    auto         bp  = tu_params();
    // Specks, not a solid tone: decisions vary cell by cell.
    spray(vol, 0, 10.f, 10.f, 5.f, 0.3f);
    REQUIRE(airbrush_bake_volume(vol, bp));
    REQUIRE(total_area_of(vol, 2) > 0.);
    // An airbrushed facet of the top near the middle (specks: not every facet carries one).
    int filled = -1;
    {
        const Vec3f p  = top_point(part.its(), 10.3f, 10.6f);
        float       bd = std::numeric_limits<float>::max();
        for (int t : vol.airbrush_field->record().owned) {
            const auto &its = part.its();
            const Vec3f c   = (its.vertices[its.indices[t][0]] + its.vertices[its.indices[t][1]] + its.vertices[its.indices[t][2]]) / 3.f;
            if (std::abs(c.z() - p.z()) < 1e-3f && (c - p).squaredNorm() < bd) {
                bd     = (c - p).squaredNorm();
                filled = t;
            }
        }
    }
    REQUIRE(filled >= 0);
    // A bucket fill of one facet and a small brush dab, finer than the bake's leaves, elsewhere.
    fill_facets(vol, { filled }, EnforcerBlockerType::Extruder5);
    brush(vol, 8.4f, 9.3f, 0.3f, EnforcerBlockerType::Extruder4);
    const double brushed = total_area_of(vol, 4);
    REQUIRE(brushed > 0.);
    const auto edited = vol.mmu_segmentation_facets.get_data();

    SECTION("the same field bakes back exactly the edited paint")
    {
        AirbrushBakeStats st;
        REQUIRE(airbrush_bake_volume(vol, bp, {}, &st, OnForeignPaintEdit::Keep, true));
        CHECK(st.triangles_touched_up >= 2);
        CHECK(vol.mmu_segmentation_facets.get_data() == edited);
        CHECK(airbrush_has_touchups(vol));
    }
    SECTION("a parameter-only re-bake (new seed) re-dithers the spray but never over the touch-ups")
    {
        bp.seed = 12345;
        REQUIRE(airbrush_bake_volume(vol, bp));
        CHECK(fully(vol, 5, filled));
        CHECK_THAT(total_area_of(vol, 4), WithinAbs(brushed, 1e-6));
    }
    SECTION("scale keeps them")
    {
        vol.scale_geometry_after_creation(Vec3f(1.5f, 1.5f, 1.5f));
        REQUIRE(vol.airbrush_field);
        CHECK(fully(vol, 5, filled));
        CHECK_THAT(total_area_of(vol, 4), WithinAbs(brushed * 1.5 * 1.5, 1e-4));
    }
    SECTION("a different mesh (remesh / repair) carries them over")
    {
        const indexed_triangle_set old_its   = vol.mesh().its;
        const auto                 old_paint = vol.mmu_segmentation_facets.get_data();
        const Vec3f                probe     = (old_its.vertices[old_its.indices[filled][0]] + old_its.vertices[old_its.indices[filled][1]] +
                                   old_its.vertices[old_its.indices[filled][2]]) / 3.f;
        // The same box, triangulated twice as fine, in the same place.
        indexed_triangle_set fine = tu_box(20, 20, 10, 0.5);
        const Vec3d          off  = bounding_box(old_its).min - bounding_box(fine).min;
        for (auto &v : fine.vertices)
            v += off.cast<float>();
        vol.set_mesh(TriangleMesh(fine));
        vol.mmu_segmentation_facets.reset();
        REQUIRE(airbrush_after_mesh_replaced(vol, old_its, old_paint));
        int   nf = -1;
        float bd = std::numeric_limits<float>::max();
        for (size_t f = 0; f < fine.indices.size(); ++f) {
            const Vec3f c = (fine.vertices[fine.indices[f][0]] + fine.vertices[fine.indices[f][1]] + fine.vertices[fine.indices[f][2]]) / 3.f;
            if ((c - probe).squaredNorm() < bd) {
                bd = (c - probe).squaredNorm();
                nf = int(f);
            }
        }
        REQUIRE(nf >= 0);
        CHECK(area_of(vol, vol.mmu_segmentation_facets.get_data(), 5, nf) > 0.9 * facet_area(fine, nf));
        CHECK(total_area_of(vol, 4) > 0.5 * brushed);
    }
}

TEST_CASE("Airbrush touch-ups: airbrush -> other tool -> airbrush, five times", "[Airbrush][AirbrushTouchups]")
{
    TuPart       part;
    ModelVolume &vol = *part.vol;
    const auto   bp  = tu_params();
    std::vector<int> fills;
    for (int round = 0; round < 5; ++round) {
        // Sprays that do not overlap: where a new spray lands on a touch-up, the spray wins.
        const float x = 2.f + 4.f * float(round);
        spray(vol, round % 2, x, 10.f, 1.5f, 0.8f);
        REQUIRE(airbrush_bake_volume(vol, bp));
        // Every earlier touch-up is still there after the bake.
        for (int f : fills)
            CHECK(fully(vol, 5, f));
        // Another tool fills one airbrushed facet.
        const int f = top_facet(part.its(), x + 0.3f, 10.6f);
        REQUIRE(f >= 0);
        fill_facets(vol, { f }, EnforcerBlockerType::Extruder5);
        fills.push_back(f);
    }
    REQUIRE(airbrush_bake_volume(vol, bp));
    for (int f : fills)
        CHECK(fully(vol, 5, f));
    // Nothing drifts: baking again changes nothing.
    const auto settled = vol.mmu_segmentation_facets.get_data();
    REQUIRE(airbrush_bake_volume(vol, bp));
    CHECK(vol.mmu_segmentation_facets.get_data() == settled);
}

TEST_CASE("Airbrush touch-ups: bake timings with and without touch-ups", "[AirbrushTouchupBench][.]")
{
    // About 1.28M facets (a 0.05 mm grid).
    TuPart       part(0.05);
    ModelVolume &vol = *part.vol;
    const auto   bp  = tu_params();
    spray(vol, 0, 10.f, 10.f, 8.f, 0.6f);
    auto time_ms = [](auto &&fn) {
        const auto t0 = std::chrono::steady_clock::now();
        fn();
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    };
    const double first = time_ms([&] { REQUIRE(airbrush_bake_volume(vol, bp)); });
    const double again = time_ms([&] { REQUIRE(airbrush_bake_volume(vol, bp)); });
    std::vector<int> fills;
    for (int i = 0; i < 200; ++i)
        fills.push_back(top_facet(part.its(), 4.f + 0.06f * float(i), 10.f + 0.03f * float(i % 50)));
    fill_facets(vol, fills, EnforcerBlockerType::Extruder5);
    AirbrushBakeStats st;
    const double kept = time_ms([&] { REQUIRE(airbrush_bake_volume(vol, bp, {}, &st)); });
    const BakeRecord &rec = vol.airbrush_field->record();
    std::cout << "AirbrushTouchupBench: " << part.its().indices.size() << " facets, " << rec.owned.size() << " airbrushed; first bake " << first
              << " ms, re-bake " << again << " ms, re-bake keeping " << st.triangles_touched_up << " touched-up triangles " << kept
              << " ms; blob " << vol.airbrush_field->to_blob().size() << " bytes (under " << rec.under.bitstream.size() / 8 << ", baked "
              << rec.baked.bitstream.size() / 8 << "), paint " << vol.mmu_segmentation_facets.get_data().bitstream.size() / 8 << " bytes"
              << std::endl;
    CHECK(st.triangles_touched_up > 0);
}
