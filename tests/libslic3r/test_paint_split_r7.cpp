// Paint Split R7 (tests/design_paint_split.md section 9): the Shell style (R7c/R7d; R7's Projected was removed in R7d),
// and the cut-wall smoothness metrics section 9 measures every style with (also the hidden harness over the owner's models, [PaintSplitSmoothness]).
#include <catch2/catch.hpp>

#include <libslic3r/AABBMesh.hpp>
#include <libslic3r/DrawCut.hpp>
#include <libslic3r/Model.hpp>
#include <libslic3r/PaintSplit.hpp>
#include <libslic3r/PaintSplitEngine.hpp>
#include <libslic3r/PaintSplitPreview.hpp>
#include <libslic3r/PrintConfig.hpp>
#include <libslic3r/TriangleMesh.hpp>
#include <libslic3r/TriangleSelector.hpp>

#include <Eigen/Eigenvalues>
#include <Eigen/QR>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;
using Catch::Matchers::WithinRel;

namespace {

const double R7_PI = 3.14159265358979323846;

TriangleSelector::TriangleSplittingData r7_mask_where(const indexed_triangle_set& its, const std::function<bool(int, const Vec3d&)>& pick)
{
    TriangleMesh     tm(its);
    TriangleSelector sel(tm);
    for (int i = 0; i < int(its.indices.size()); ++i) {
        const Vec3i32& t = its.indices[i];
        const Vec3d    g = (its.vertices[t[0]] + its.vertices[t[1]] + its.vertices[t[2]]).cast<double>() / 3.;
        if (pick(i, g))
            sel.set_facet(i, EnforcerBlockerType::ENFORCER);
    }
    return sel.serialize();
}

void r7_require_closed(const indexed_triangle_set& its)
{
    std::map<std::pair<int, int>, int> use;
    for (const Vec3i32& t : its.indices)
        for (int k = 0; k < 3; ++k)
            ++use[{ std::min(t[k], t[(k + 1) % 3]), std::max(t[k], t[(k + 1) % 3]) }];
    int once = 0, many = 0;
    for (const auto& [e, n] : use) {
        once += n == 1;
        many += n > 2;
    }
    CAPTURE(its.indices.size());
    CHECK(once == 0);
    CHECK(many == 0);
}

// ------------------------------------------------------------------------------------------------ wall metrics
// Section 9.1: what "smooth" is measured by, on a cut wall (the faces a cut makes inside the part).
struct R7Wall
{
    size_t tris{ 0 };
    double area{ 0. };         // mm2
    double tris_per_cm2{ 0. };
    double dih_mean{ 0. };     // degrees between neighbouring triangles' normals, mean by shared edge length
    double gt30{ 0. };         // share of the shared edge length whose angle is over 30 degrees (folds, steps)
    double bend{ 0. };         // sum(edge length x angle) / area, degrees per mm: the total turning per mm, which for a
                               // smooth wall does not depend on the tessellation (it converges to the mean curvature)
    double dev_rms{ 0. }, dev_p95{ 0. }, dev_max{ 0. }; // distance (mm) from a quadric fitted to the wall within 1.5 mm,
                               // on area-uniform samples (so a coarse and a fine mesh of one surface score alike)
    double seam_len{ 0. };     // mm of the wall's boundary (where it meets the skin)
    double seam_turn{ 0. };    // degrees of turning per mm along that boundary: a circle of radius r is 57.3 / r
};

std::ostream& operator<<(std::ostream& os, const R7Wall& w)
{
    os << w.tris << " tris, " << w.area << " mm2, " << w.tris_per_cm2 << " tris/cm2; dihedral mean " << w.dih_mean << " deg, >30 deg "
       << 100. * w.gt30 << " %, bend " << w.bend << " deg/mm; fit dev rms " << w.dev_rms << " p95 " << w.dev_p95 << " max " << w.dev_max
       << " mm; seam " << w.seam_len << " mm, turning " << w.seam_turn << " deg/mm";
    return os;
}

// `walls_along` (optional, a projected claim's patch directions): only triangles parallel to one of them (the ruled walls,
// |n.d| under 0.25) count in the dihedral and the fit, so the floor behind the skin and the designed wall-to-floor edge
// do not count as roughness. The seam always uses every one.
R7Wall r7_wall(const indexed_triangle_set& face, const std::vector<Vec3d>* walls_along = nullptr)
{
    R7Wall out;
    const size_t nf = face.indices.size();
    if (nf == 0)
        return out;
    std::vector<Vec3d>  n(nf);
    std::vector<double> a(nf);
    std::vector<char>   keep(nf, 1);
    for (size_t f = 0; f < nf; ++f) {
        const Vec3i32& t = face.indices[f];
        const Vec3d    c = (face.vertices[t[1]] - face.vertices[t[0]]).cast<double>().cross((face.vertices[t[2]] - face.vertices[t[0]]).cast<double>());
        a[f]             = 0.5 * c.norm();
        n[f]             = a[f] > 1e-14 ? Vec3d(c.normalized()) : Vec3d::Zero();
        if (walls_along != nullptr && !walls_along->empty() &&
            std::none_of(walls_along->begin(), walls_along->end(), [&](const Vec3d& d) { return std::abs(n[f].dot(d)) < 0.25; }))
            keep[f] = 0;
        out.area += a[f];
    }
    out.tris         = nf;
    out.tris_per_cm2 = out.area > 0. ? double(nf) / out.area * 100. : 0.;
    // Edges: shared (dihedral) and boundary (seam).
    std::map<std::pair<int, int>, std::vector<int>> edges;
    std::map<int, std::vector<int>>                 next_of; // directed boundary edges a -> b
    for (size_t f = 0; f < nf; ++f)
        for (int k = 0; k < 3; ++k) {
            const int p = face.indices[f][k], q = face.indices[f][(k + 1) % 3];
            edges[{ std::min(p, q), std::max(p, q) }].push_back(int(f));
        }
    double sum = 0., lsum = 0., l30 = 0., kept_area = 0.;
    for (size_t f = 0; f < nf; ++f)
        if (keep[f])
            kept_area += a[f];
    for (const auto& [e, fs] : edges) {
        const double l = (face.vertices[size_t(e.first)] - face.vertices[size_t(e.second)]).cast<double>().norm();
        if (fs.size() == 1) {
            out.seam_len += l;
            const Vec3i32& t = face.indices[size_t(fs[0])];
            for (int k = 0; k < 3; ++k)
                if (std::min(t[k], t[(k + 1) % 3]) == e.first && std::max(t[k], t[(k + 1) % 3]) == e.second)
                    next_of[t[k]].push_back(t[(k + 1) % 3]);
            continue;
        }
        if (fs.size() != 2 || !keep[size_t(fs[0])] || !keep[size_t(fs[1])] || a[size_t(fs[0])] < 1e-10 || a[size_t(fs[1])] < 1e-10)
            continue;
        const double ang = std::acos(std::clamp(n[size_t(fs[0])].dot(n[size_t(fs[1])]), -1., 1.)) * 180. / R7_PI;
        sum += l * ang;
        lsum += l;
        if (ang > 30.)
            l30 += l;
    }
    out.dih_mean = lsum > 0. ? sum / lsum : 0.;
    out.gt30     = lsum > 0. ? l30 / lsum : 0.;
    out.bend     = kept_area > 0. ? sum / kept_area : 0.;
    // Seam turning: the boundary chained into walks and resampled every 0.5 mm (so the boolean's tiny edges and float
    // noise do not count), then the turning between consecutive resampled steps summed.
    double turn = 0., turn_len = 0.;
    {
        // Walk the directed boundary edges; where a vertex has several (a pinch of the boolean's output), take any one
        // not walked yet. Each walk ends where it cannot go on; walks under 5 mm are left out.
        std::map<int, std::vector<int>> nxt = next_of;
        std::map<std::pair<int, int>, char> walked;
        for (const auto& [start, dummy] : next_of) {
            std::vector<Vec3d> loop;
            int                cur = start;
            for (;;) {
                loop.push_back(face.vertices[size_t(cur)].cast<double>());
                int to = -1;
                for (int q : nxt[cur])
                    if (!walked[{ cur, q }]) {
                        to = q;
                        break;
                    }
                if (to < 0)
                    break;
                walked[{ cur, to }] = 1;
                cur                 = to;
            }
            if (loop.size() < 4)
                continue;
            const bool closed = cur == start;
            if (closed)
                loop.pop_back();
            double len = 0.;
            for (size_t i = 0; i + (closed ? 0 : 1) < loop.size(); ++i)
                len += (loop[(i + 1) % loop.size()] - loop[i]).norm();
            if (len < 5.)
                continue;
            const size_t       m = std::max<size_t>(8, size_t(len / 0.5));
            std::vector<Vec3d> rs;
            size_t             seg = 0;
            double             s0 = 0., sl = (loop[1] - loop[0]).norm();
            for (size_t k = 0; k < m; ++k) {
                const double at = len * double(k) / double(m);
                while (seg + 1 < loop.size() && s0 + sl < at) {
                    s0 += sl;
                    ++seg;
                    sl = (loop[(seg + 1) % loop.size()] - loop[seg]).norm();
                }
                const double t = sl > 1e-12 ? std::clamp((at - s0) / sl, 0., 1.) : 0.;
                rs.push_back(loop[seg] + t * (loop[(seg + 1) % loop.size()] - loop[seg]));
            }
            for (size_t k = closed ? 0 : 1; k + (closed ? 0 : 1) < rs.size(); ++k) {
                const Vec3d d0 = rs[k] - rs[(k + rs.size() - 1) % rs.size()], d1 = rs[(k + 1) % rs.size()] - rs[k];
                if (d0.squaredNorm() < 1e-16 || d1.squaredNorm() < 1e-16)
                    continue;
                turn += std::acos(std::clamp(d0.normalized().dot(d1.normalized()), -1., 1.)) * 180. / R7_PI;
            }
            turn_len += len;
        }
    }
    out.seam_turn = turn_len > 0. ? turn / turn_len : 0.;

    // Quadric fit on area-uniform samples of the kept triangles.
    std::vector<Vec3d> s;
    {
        const double density = kept_area > 0. ? std::min(50., 60000. / kept_area) : 0.; // samples per mm2
        std::mt19937 rng(7);
        std::uniform_real_distribution<double> U(0., 1.);
        double carry = 0.;
        for (size_t f = 0; f < nf; ++f) {
            if (!keep[f])
                continue;
            carry += a[f] * density;
            const Vec3i32& t = face.indices[f];
            const Vec3d    A = face.vertices[t[0]].cast<double>(), B = face.vertices[t[1]].cast<double>(), C = face.vertices[t[2]].cast<double>();
            while (carry >= 1.) {
                carry -= 1.;
                double r1 = U(rng), r2 = U(rng);
                if (r1 + r2 > 1.)
                    r1 = 1. - r1, r2 = 1. - r2;
                s.push_back(A + r1 * (B - A) + r2 * (C - A));
            }
        }
    }
    const double R = 1.5;
    auto key = [R](const Vec3d& p) {
        return (int64_t(std::floor(p.x() / R)) * 73856093) ^ (int64_t(std::floor(p.y() / R)) * 19349663) ^ (int64_t(std::floor(p.z() / R)) * 83492791);
    };
    std::unordered_map<int64_t, std::vector<int>> grid;
    for (int i = 0; i < int(s.size()); ++i)
        grid[key(s[size_t(i)])].push_back(i);
    std::vector<double> dev;
    const size_t        stride = std::max<size_t>(1, s.size() / 4000);
    for (size_t i = 0; i < s.size(); i += stride) {
        const Vec3d& q = s[i];
        std::vector<Vec3d> nb;
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dz = -1; dz <= 1; ++dz) {
                    const Vec3d c  = q + R * Vec3d(dx, dy, dz);
                    const auto  it = grid.find(key(c));
                    if (it == grid.end())
                        continue;
                    for (int j : it->second)
                        if ((s[size_t(j)] - q).squaredNorm() <= R * R)
                            nb.push_back(s[size_t(j)]);
                }
        // The hash may list a cell twice (collisions are rare); duplicates only weight the fit.
        if (nb.size() < 15)
            continue;
        Vec3d c = Vec3d::Zero();
        for (const Vec3d& p : nb)
            c += p;
        c /= double(nb.size());
        Eigen::Matrix3d cov = Eigen::Matrix3d::Zero();
        for (const Vec3d& p : nb)
            cov += (p - c) * (p - c).transpose();
        Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> es(cov);
        const Vec3d ez = es.eigenvectors().col(0), ex = es.eigenvectors().col(2), ey = es.eigenvectors().col(1);
        Eigen::MatrixXd M(nb.size(), 6);
        Eigen::VectorXd z(nb.size());
        for (size_t j = 0; j < nb.size(); ++j) {
            const Vec3d  d = nb[j] - c;
            const double x = d.dot(ex), y = d.dot(ey);
            M.row(Eigen::Index(j)) << 1., x, y, x * x, x * y, y * y;
            z(Eigen::Index(j)) = d.dot(ez);
        }
        const Eigen::VectorXd coef = M.colPivHouseholderQr().solve(z);
        const Vec3d           d    = q - c;
        const double          x = d.dot(ex), y = d.dot(ey);
        const double          fit = coef(0) + coef(1) * x + coef(2) * y + coef(3) * x * x + coef(4) * x * y + coef(5) * y * y;
        dev.push_back(std::abs(d.dot(ez) - fit));
    }
    if (!dev.empty()) {
        std::sort(dev.begin(), dev.end());
        double sq = 0.;
        for (double d : dev)
            sq += d * d;
        out.dev_rms = std::sqrt(sq / double(dev.size()));
        out.dev_p95 = dev[size_t(0.95 * double(dev.size() - 1))];
        out.dev_max = dev.back();
    }
    return out;
}

// The real walls of one claim, cut as Apply cuts (the booleans, without the keep-connected rule).
indexed_triangle_set r7_walls(const indexed_triangle_set& mesh, const PaintSplitClaim& claim)
{
    const std::vector<indexed_triangle_set> w = paint_split_claim_cut_surfaces(mesh, { &claim }, nullptr, true);
    return w.empty() ? indexed_triangle_set() : w.front();
}

// The badge fixture: a sphere (r 15) painted where the centroid lies beyond 9 mm along a tilted axis, so the paint line
// is the facets' staircase across the sphere's grid, as a brushed or picked patch is.
struct R7Badge
{
    indexed_triangle_set mesh;
    PaintSplitRegion     region;
    Vec3d                axis;
};
R7Badge r7_badge()
{
    R7Badge b;
    b.mesh = its_make_sphere(15., 2. * R7_PI / 96.);
    b.axis = Vec3d(0.3, 0.2, 1.).normalized();
    const Vec3d ax = b.axis;
    b.region = paint_split_region(b.mesh, r7_mask_where(b.mesh, [ax](int, const Vec3d& g) { return g.dot(ax) > 9.; }));
    REQUIRE(b.region.error == PaintSplitError::None);
    REQUIRE(b.region.num_components() == 1);
    return b;
}

// A closed cylinder (radius r, height h, base at z 0) with `rings` rows of side facets, so a band can be painted by facet.
indexed_triangle_set r7_cylinder(double r, double h, int segs, int rings)
{
    indexed_triangle_set its;
    for (int j = 0; j <= rings; ++j)
        for (int i = 0; i < segs; ++i) {
            const double a = 2. * R7_PI * double(i) / double(segs);
            its.vertices.emplace_back(float(r * std::cos(a)), float(r * std::sin(a)), float(h * double(j) / double(rings)));
        }
    const int bottom = int(its.vertices.size()), top = bottom + 1;
    its.vertices.emplace_back(0.f, 0.f, 0.f);
    its.vertices.emplace_back(0.f, 0.f, float(h));
    auto id = [segs](int i, int j) { return j * segs + (i % segs); };
    for (int j = 0; j < rings; ++j)
        for (int i = 0; i < segs; ++i) {
            its.indices.emplace_back(id(i, j), id(i + 1, j), id(i + 1, j + 1));
            its.indices.emplace_back(id(i, j), id(i + 1, j + 1), id(i, j + 1));
        }
    for (int i = 0; i < segs; ++i) {
        its.indices.emplace_back(bottom, id(i + 1, 0), id(i, 0));
        its.indices.emplace_back(top, id(i, rings), id(i + 1, rings));
    }
    return its;
}

// A closed solid of revolution about z: the profile's (radius, z) points from the bottom up, each a ring of `segs`
// vertices (radius 0 is not allowed), closed by a fan at the bottom and the top.
indexed_triangle_set r7_revolve(const std::vector<std::pair<double, double>>& profile, int segs)
{
    indexed_triangle_set its;
    const int rings = int(profile.size());
    for (const auto& [r, z] : profile)
        for (int i = 0; i < segs; ++i) {
            const double a = 2. * R7_PI * double(i) / double(segs);
            its.vertices.emplace_back(float(r * std::cos(a)), float(r * std::sin(a)), float(z));
        }
    const int bottom = int(its.vertices.size()), top = bottom + 1;
    its.vertices.emplace_back(0.f, 0.f, float(profile.front().second));
    its.vertices.emplace_back(0.f, 0.f, float(profile.back().second));
    auto id = [segs](int i, int j) { return j * segs + (i % segs); };
    for (int j = 0; j + 1 < rings; ++j)
        for (int i = 0; i < segs; ++i) {
            its.indices.emplace_back(id(i, j), id(i + 1, j), id(i + 1, j + 1));
            its.indices.emplace_back(id(i, j), id(i + 1, j + 1), id(i, j + 1));
        }
    for (int i = 0; i < segs; ++i) {
        its.indices.emplace_back(bottom, id(i + 1, 0), id(i, 0));
        its.indices.emplace_back(top, id(i, rings - 1), id(i + 1, rings - 1));
    }
    return its;
}

// R7h: the walls' lean as run over depth (tan of the angle) for a Taper in percent.
double r7_tan(double taper) { return std::tan(paint_split_taper_angle(taper)); }

// R7c: the Shell style (2 mm, taper 10 %, the default core rule). Key depth 0 (R7f's cone at a limb's end) unless set.
PaintSplitSkinParams r7_shell(double depth = 2., double taper = 10., double enclose = 0.55)
{
    PaintSplitSkinParams p;
    p.style         = PaintSplitStyle::Shell;
    p.depth         = depth;
    p.taper_pct     = taper;
    p.shell_enclose = enclose;
    return p;
}

} // namespace

// The owner's R7b hand test (2026-12-03): Projected "cut straight down and too deep, and stripped the skin off the legs".
// The reference he showed: a skin of constant depth that follows the surface, short walls with a slight taper, and a leg
// painted all round coming off solid.

TEST_CASE("Paint split R7c: the shell badge is a skin of constant depth behind its paint, its walls tapered", "[PaintSplit][PaintSplitR7]")
{
    const R7Badge        b    = r7_badge();
    const PaintSplitPart part = paint_split_prepare_part(b.mesh);
    REQUIRE(part.ok);
    const PaintSplitClaim claim = paint_split_nearest_cutter(part, b.region, 0, r7_shell());
    REQUIRE(claim.error == PaintSplitError::None);
    REQUIRE(!claim.mesh.indices.empty());
    CHECK_FALSE(claim.complement);
    r7_require_closed(claim.mesh);
    const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(b.mesh, b.region, { 0 }, r7_shell());
    REQUIRE(m.ok());
    REQUIRE(m.pieces.size() == 1);
    r7_require_closed(m.pieces[0]);
    r7_require_closed(m.body);
    CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-6));
    // Every point of the piece lies within Depth of the sphere's skin (radius 15): the floor follows the surface, a
    // sphere of radius 13 under the cap, not a plane behind its deepest point.
    double rmin = 15.;
    for (const Vec3f& v : m.pieces[0].vertices)
        rmin = std::min(rmin, double(v.cast<double>().norm()));
    CHECK(rmin > 12.85);
    CHECK(rmin < 13.15);
    // The skin cap's volume is about its area x 2 mm (less, as the sphere narrows inward, and the taper).
    CHECK(m.piece_volume[0] > 0.75 * b.region.area[0] * 2.);
    CHECK(m.piece_volume[0] < 1.02 * b.region.area[0] * 2.);
    // The taper leans the walls in: the floor's rim lies taper x depth inside the paint line, so 30 % takes about
    // perimeter x depth^2 x 0.3 / 2 (the badge's rim is a circle of radius about 12 at 9 mm along the axis: 45 mm3) less
    // than a straight wall.
    const PaintSplitMultiPieces straight = paint_split_assign_nearest_multi(b.mesh, b.region, { 0 }, r7_shell(2., 0.));
    const PaintSplitMultiPieces lean     = paint_split_assign_nearest_multi(b.mesh, b.region, { 0 }, r7_shell(2., 30.));
    REQUIRE(straight.ok());
    REQUIRE(lean.ok());
    const double less = straight.piece_volume[0] - lean.piece_volume[0];
    CAPTURE(straight.piece_volume[0], lean.piece_volume[0], m.piece_volume[0]);
    // (R7h: the 30 % lean is now tan(30.6 degrees), not 0.3.)
    const double steeper = r7_tan(30.) / 0.3;
    CHECK(less > 25. * steeper);
    CHECK(less < 70. * steeper);
    CHECK(m.piece_volume[0] < straight.piece_volume[0]);
    CHECK(m.piece_volume[0] > lean.piece_volume[0]);
    // A cap is no wrapped feature: its core (out to where the rest of the sphere is nearer) stays with the body.
    CHECK(claim.stats.shell_cores_filled == 0);
}

TEST_CASE("Paint split R7c: a rod painted all round comes off solid; a band round a thick part stays a skin", "[PaintSplit][PaintSplitR7]")
{
    // A rod (radius 4, 25 mm) standing on a disc (radius 15, 10 mm), its side and top painted: the leg case.
    std::vector<std::pair<double, double>> prof{ { 15., 0. }, { 15., 10. } };
    for (int j = 0; j <= 50; ++j)
        prof.emplace_back(4., 10. + 25. * double(j) / 50.);
    const indexed_triangle_set rod = r7_revolve(prof, 96);
    const PaintSplitRegion     r   = paint_split_region(rod, r7_mask_where(rod, [](int, const Vec3d& g) { return g.z() > 10.1 && std::hypot(g.x(), g.y()) < 4.5; }));
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() == 1);
    const double rod_volume = R7_PI * 16. * 25.;
    const PaintSplitMultiPieces solid = paint_split_assign_nearest_multi(rod, r, { 0 }, r7_shell());
    REQUIRE(solid.ok());
    r7_require_closed(solid.pieces[0]);
    r7_require_closed(solid.body);
    CHECK_THAT(solid.piece_volume[0] + solid.body_volume + solid.loose_volume, WithinRel(solid.source_volume, 1e-6));
    CHECK(solid.claims[0].shell_cores_filled == 1);
    CAPTURE(solid.piece_volume[0], rod_volume, solid.claims[0].shell_core_floor);
    // Solid: the rod's middle is the piece's (only the wedge where the disc's top is nearer, at the rod's foot, stays).
    CHECK(solid.piece_volume[0] > 0.85 * rod_volume);
    {
        // A point on the axis half way up belongs to the piece: the piece's volume above z 20 is the rod's there.
        double above = 0.;
        for (const Vec3i32& t : solid.pieces[0].indices) {
            const Vec3d a = solid.pieces[0].vertices[t[0]].cast<double>(), b2 = solid.pieces[0].vertices[t[1]].cast<double>(),
                        c = solid.pieces[0].vertices[t[2]].cast<double>();
            // The divergence theorem with the field (0, 0, max(z - 20, 0)): the volume above z 20, for a closed mesh.
            const Vec3d  n  = 0.5 * (b2 - a).cross(c - a);
            const double zc = (a.z() + b2.z() + c.z()) / 3.;
            above += n.z() * std::max(0., zc - 20.);
        }
        CHECK_THAT(above, WithinRel(R7_PI * 16. * 15., 0.06));
    }
    // Without the core rule the rod is stripped to a 2 mm skin.
    const PaintSplitMultiPieces skin = paint_split_assign_nearest_multi(rod, r, { 0 }, r7_shell(2., 10., 0.));
    REQUIRE(skin.ok());
    CHECK(skin.piece_volume[0] < 0.8 * rod_volume);
    CHECK(skin.claims[0].shell_cores == 0);

    // A band round a thick cylinder (radius 10): the floor wraps the core only round its side; the core's top and bottom
    // are where the cylinder's other skin is nearer, so it stays, and the piece is a ring 2 mm deep.
    const indexed_triangle_set cyl = r7_cylinder(10., 30., 90, 60);
    const PaintSplitRegion     band = paint_split_region(cyl, r7_mask_where(cyl, [&](int i, const Vec3d& g) {
        return std::abs(g.z() - 15.) < 4. && std::abs(its_face_normal(cyl, i).z()) < 0.5;
    }));
    REQUIRE(band.error == PaintSplitError::None);
    const PaintSplitMultiPieces ring = paint_split_assign_nearest_multi(cyl, band, { 0 }, r7_shell());
    REQUIRE(ring.ok());
    r7_require_closed(ring.pieces[0]);
    CHECK_THAT(ring.piece_volume[0] + ring.body_volume + ring.loose_volume, WithinRel(ring.source_volume, 1e-6));
    CHECK(ring.claims[0].shell_cores_filled == 0);
    double rmin = 10.;
    for (const Vec3f& v : ring.pieces[0].vertices)
        rmin = std::min(rmin, std::hypot(double(v.x()), double(v.y())));
    CHECK(rmin > 7.85);
    CHECK(ring.body_volume > R7_PI * 7.9 * 7.9 * 30.);
}

TEST_CASE("Paint split R7c: Shell and its taper are part of a claim's key; the nearest skin's key is unchanged", "[PaintSplit][PaintSplitR7]")
{
    const R7Badge        b    = r7_badge();
    const PaintSplitPart part = paint_split_prepare_part(b.mesh);
    REQUIRE(part.ok);
    PaintSplitSkinParams nsk;
    nsk.depth                 = 2.;
    PaintSplitSkinParams nsk2 = nsk;
    nsk2.shell_enclose        = 0.3; // Shell's only: ignored by the nearest skin
    const uint64_t kn = paint_split_claim_key(part, b.region, 0, nsk), kn2 = paint_split_claim_key(part, b.region, 0, nsk2);
    const uint64_t ks = paint_split_claim_key(part, b.region, 0, r7_shell()), ks2 = paint_split_claim_key(part, b.region, 0, r7_shell(2., 20.)),
                   ks3 = paint_split_claim_key(part, b.region, 0, r7_shell(2., 10., 0.));
    CHECK(kn == kn2);
    CHECK(kn != ks);
    CHECK(ks != ks2);
    CHECK(ks != ks3);
}

TEST_CASE("Paint split R7c: a separate shell in front of the paint is never cut by the shell", "[PaintSplit][PaintSplitR7]")
{
    // The R7 fixture: a small sphere floating 0.5 mm in front of the badge.
    const R7Badge        b    = r7_badge();
    indexed_triangle_set mesh = b.mesh;
    indexed_triangle_set blob = its_make_sphere(1.5, 2. * R7_PI / 32.);
    for (Vec3f& p : blob.vertices)
        p += (b.axis * 17.).cast<float>();
    const double blob_volume = its_volume(blob);
    its_merge(mesh, blob);
    const Vec3d            ax = b.axis;
    const PaintSplitRegion r  = paint_split_region(mesh, r7_mask_where(mesh, [ax](int, const Vec3d& g) { return g.dot(ax) > 9. && g.norm() < 15.5; }));
    REQUIRE(r.error == PaintSplitError::None);
    int comp = 0;
    for (int c = 1; c < int(r.num_components()); ++c)
        if (r.area[size_t(c)] > r.area[size_t(comp)])
            comp = c;
    const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(mesh, r, { comp }, r7_shell());
    REQUIRE(m.ok());
    CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-6));
    const PaintSplitMultiPieces alone = paint_split_assign_nearest_multi(b.mesh, b.region, { 0 }, r7_shell());
    REQUIRE(alone.ok());
    // The piece is the badge's shell alone; the blob stays whole on the rest's side.
    CHECK_THAT(m.piece_volume[0], WithinRel(alone.piece_volume[0], 0.01));
    CHECK_THAT(m.body_volume + m.loose_volume, WithinRel(alone.body_volume + alone.loose_volume + blob_volume, 0.002));
}

// R7d (the owner's R7c hand test, 2026-12-04: "Taper 40 % looks straight; 0 % does a poor job"). A thick disc (radius 20,
// 20 mm) painted on its top inside radius 8, cut as a 3 mm Shell: the wall's lean, measured on the piece, follows Taper and
// its direction; every cut is one closed piece with no flaps.
namespace {
void r7_dump_obj(const std::string& path, const indexed_triangle_set& its);
struct R7Plate
{
    indexed_triangle_set mesh;
    PaintSplitRegion     region;
};
R7Plate r7_plate()
{
    R7Plate                                p;
    std::vector<std::pair<double, double>> prof{ { 20., 0. }, { 20., 20. } };
    for (int j = 1; j < 40; ++j)
        prof.emplace_back(20. - 0.5 * double(j), 20.);
    p.mesh   = r7_revolve(prof, 192);
    p.region = paint_split_region(p.mesh, r7_mask_where(p.mesh, [](int, const Vec3d& g) { return g.z() > 19.9 && std::hypot(g.x(), g.y()) < 8.; }));
    REQUIRE(p.region.error == PaintSplitError::None);
    REQUIRE(p.region.num_components() == 1);
    return p;
}
// The wall's lean as the slope of its radius over depth (positive = the piece widens towards the floor, out): the piece
// sliced at 0.75 and 2.25 mm deep (clear of the skin and the floor, which are flat), its widest point at each.
double r7_plate_lean(const indexed_triangle_set& piece)
{
    auto radius_at = [&piece](double depth) {
        const double z = 20. - depth;
        double       r = 0.;
        int          n = 0;
        for (const Vec3i32& t : piece.indices)
            for (int k = 0; k < 3; ++k) {
                const Vec3d a = piece.vertices[t[k]].cast<double>(), b = piece.vertices[t[(k + 1) % 3]].cast<double>();
                if ((a.z() < z) == (b.z() < z))
                    continue;
                const Vec3d p = a + (b - a) * ((z - a.z()) / (b.z() - a.z()));
                r = std::max(r, std::hypot(p.x(), p.y()));
                ++n;
            }
        REQUIRE(n > 20);
        return r;
    };
    return (radius_at(2.25) - radius_at(0.75)) / 1.5;
}
} // namespace

TEST_CASE("Paint split R7d: the shell's wall leans by Taper, in or out", "[PaintSplit][PaintSplitR7]")
{
    const R7Plate        pl   = r7_plate();
    const PaintSplitPart part = paint_split_prepare_part(pl.mesh);
    REQUIRE(part.ok);
    struct Case { double taper; bool out; };
    // (R7h: Out stops at 50 %, 45 degrees, R7d's top angle; at 100 % Out, 60 degrees, the undercut's cut face leaves about
    // 6 % of its area in crumbs, a known limit.)
    for (const Case c : { Case{ 0., false }, Case{ 0., true }, Case{ 15., false }, Case{ 40., false }, Case{ 100., false }, Case{ 15., true },
                          Case{ 40., true }, Case{ 50., true } }) {
        PaintSplitSkinParams p = r7_shell(3., c.taper);
        p.taper_out            = c.out;
        const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(pl.mesh, pl.region, { 0 }, p);
        REQUIRE(m.ok());
        REQUIRE(m.pieces.size() == 1);
        r7_require_closed(m.pieces[0]);
        r7_require_closed(m.body);
        CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-5)); // 25 cm3 in float vertices
        CHECK(m.loose.empty());
        CHECK(m.claims[0].shell_cores_filled == 0);
        const double lean = r7_plate_lean(m.pieces[0]);
        // R7e: 0 % is straight (In and Out alike), every other taper leans as asked.
        const double want = (c.out ? 1. : -1.) * r7_tan(c.taper);
        CAPTURE(c.taper, c.out, lean, want, m.piece_volume[0]);
        CHECK(std::abs(lean - want) < std::max(0.06, 0.06 * std::abs(want)));
        // The volume: a frustum 3 mm deep from radius 8 at the paint line to 8 -/+ 3 taper at the floor.
        const double r1 = 8. + 3. * want;
        CHECK_THAT(m.piece_volume[0], WithinRel(R7_PI * 3. / 3. * (64. + 8. * r1 + r1 * r1), 0.06));
        // Clean: the cut face inside the part is one piece (wall and floor), no flaps or slivers beside it.
        const PaintSplitClaim                   claim = paint_split_nearest_cutter(part, pl.region, 0, p);
        const std::vector<indexed_triangle_set> cs    = paint_split_claim_cut_surfaces(part.mesh, { &claim }, nullptr, true);
        REQUIRE(cs.size() == 1);
        if (const char* dump = std::getenv("PAINT_SPLIT_DUMP"); dump != nullptr && *dump != 0) {
            const std::string base = std::string(dump) + "/plate_t" + std::to_string(int(c.taper)) + (c.out ? "o" : "");
            r7_dump_obj(base + "_piece.obj", m.pieces[0]);
            r7_dump_obj(base + "_cut.obj", cs[0]);
        }
        // (r7_cut_stats lives with the harness below; here the piece count by its own pass.) Show cut draws a Shell exactly.
        std::map<std::pair<int, int>, std::vector<int>> edges;
        for (size_t f = 0; f < cs[0].indices.size(); ++f)
            for (int k = 0; k < 3; ++k) {
                const int a = cs[0].indices[f][k], b = cs[0].indices[f][(k + 1) % 3];
                edges[{ std::min(a, b), std::max(a, b) }].push_back(int(f));
            }
        std::vector<int> parent(cs[0].indices.size());
        for (size_t f = 0; f < parent.size(); ++f)
            parent[f] = int(f);
        auto find = [&parent](int x) {
        // Iterative (a big cut surface chains deep enough to overflow the stack recursively).
        while (parent[size_t(x)] != x)
            x = parent[size_t(x)] = parent[size_t(parent[size_t(x)])];
        return x;
    };
        for (const auto& [e, fs] : edges)
            for (size_t k = 1; k < fs.size(); ++k)
                parent[size_t(find(fs[k]))] = find(fs[0]);
        std::map<int, double> root_area;
        double                total = 0.;
        for (size_t f = 0; f < parent.size(); ++f) {
            const Vec3d  a0 = cs[0].vertices[cs[0].indices[f][0]].cast<double>(), a1 = cs[0].vertices[cs[0].indices[f][1]].cast<double>(),
                         a2 = cs[0].vertices[cs[0].indices[f][2]].cast<double>();
            const double ar = 0.5 * (a1 - a0).cross(a2 - a0).norm();
            root_area[find(int(f))] += ar;
            total += ar;
        }
        double biggest = 0.;
        for (const auto& [rt, ar] : root_area)
            biggest = std::max(biggest, ar);
        CAPTURE(root_area.size(), biggest, total);
        CHECK(biggest > 0.99 * total);
        // And the coarse Show cut stage draws the same wall, to about its voxel.
        const PaintSplitMultiPieces mc = paint_split_assign_nearest_multi(pl.mesh, pl.region, { 0 }, paint_split_coarse_params(p));
        REQUIRE(mc.ok());
        CAPTURE(mc.piece_volume[0]);
        CHECK(std::abs(r7_plate_lean(mc.pieces[0]) - want) < std::max(0.15, 0.15 * std::abs(want)));
        CHECK_THAT(mc.piece_volume[0], WithinRel(m.piece_volume[0], 0.15));
    }
}

TEST_CASE("Paint split R7d: Projected is gone; a saved Projected cut loads as Shell; the taper's direction is in the key", "[PaintSplit][PaintSplitR7]")
{
    bool was = false;
    // The gizmo's archive: 0 Auto, 1 Nearest skin, 2 Projected (versions 8 and 9), 3 Shell (9 on).
    CHECK(paint_split_saved_style(8, 2, &was) == 3);
    CHECK(was);
    CHECK(paint_split_saved_style(9, 2, &was) == 3);
    CHECK(was);
    CHECK(paint_split_saved_style(9, 3, &was) == 3);
    CHECK_FALSE(was);
    CHECK(paint_split_saved_style(10, 3, &was) == 3);
    CHECK_FALSE(was);
    CHECK(paint_split_saved_style(10, 1) == 1);
    CHECK(paint_split_saved_style(10, 2, &was) == 0); // never written from version 10 on
    CHECK_FALSE(was);
    CHECK(paint_split_saved_style(8, 3) == 0);        // Shell came with version 9
    CHECK(paint_split_saved_style(7, 2) == 0);        // the retired styles before version 8
    CHECK(paint_split_saved_style(10, 7) == 0);
    CHECK(paint_split_saved_style(10, -1) == 0);
    // The library's styles: the nearest skin and Shell (1 was Projected and is not reused).
    CHECK(int(PaintSplitStyle::NearestSkin) == 0);
    CHECK(int(PaintSplitStyle::Shell) == 2);

    const R7Badge        b    = r7_badge();
    const PaintSplitPart part = paint_split_prepare_part(b.mesh);
    REQUIRE(part.ok);
    PaintSplitSkinParams in = r7_shell(3., 40.), out = in, flat = r7_shell(3., 0.), flat_out = flat;
    out.taper_out      = true;
    flat_out.taper_out = true;
    CHECK(paint_split_claim_key(part, b.region, 0, in) != paint_split_claim_key(part, b.region, 0, out));
    // At taper 0 the direction means nothing, and the key ignores it.
    CHECK(paint_split_claim_key(part, b.region, 0, flat) == paint_split_claim_key(part, b.region, 0, flat_out));
}

// ------------------------------------------------------------------------------------------------ section 9 harness
// The owner's models (run by hand): every connected colour patch of the painted figure (PAINT_SPLIT_GRINCH) and a
// one-sided patch on the bunny (PAINT_SPLIT_BUNNY, the handy model), cut by every style and setting section 9 compares.
// PAINT_SPLIT_DUMP=<dir> writes each wall as an OBJ.
namespace {

void r7_dump_obj(const std::string& path, const indexed_triangle_set& its)
{
    std::ofstream f(path);
    for (const Vec3f& v : its.vertices)
        f << "v " << v.x() << " " << v.y() << " " << v.z() << "\n";
    for (const Vec3i32& t : its.indices)
        f << "f " << t[0] + 1 << " " << t[1] + 1 << " " << t[2] + 1 << "\n";
}

// A draw-cut cutter from a paint loop, as the Draw cut tool would build it from that line: resampled at 1 mm, smoothed
// 0.3, put back on the skin, band and flat core (Depth 3 mm, Lip angle 0).
indexed_triangle_set r7_draw_cut_cutter(const indexed_triangle_set& mesh, const PaintSplitLoop& loop)
{
    DrawCutStroke stroke;
    for (const DrawCutSample& s : loop.pts)
        stroke.append(s.pos, s.normal, s.facet);
    if (const DrawCutError e = stroke.finish(1.0, 0.3, true); e != DrawCutError::None || !stroke.is_closed()) {
        WARN("  draw cut: the stroke was refused: " << draw_cut_error_message(e) << (stroke.is_closed() ? "" : " (not closed)"));
        return {};
    }
    const AABBMesh             tree(mesh);
    std::vector<DrawCutSample> path = stroke.path();
    for (DrawCutSample& s : path) {
        int   f = -1;
        Vec3d c;
        tree.squared_distance(s.pos, f, c);
        if (f >= 0) {
            s.pos    = c;
            s.normal = its_face_normal(mesh, f).cast<double>();
            s.facet  = size_t(f);
        }
    }
    stroke.set_path(path);
    BoundingBoxf3 bb;
    for (const Vec3f& v : mesh.vertices)
        bb.merge(v.cast<double>());
    DrawCutParams params;
    return draw_cut_cutter_solid(stroke, params, bb, 0., &mesh);
}

// R7d: the harness's Shell modes, s<depth>_<taper>[o][c][k<key depth>]: o leans out, c is the coarse Show cut stage; R7h:
// k sets Key depth (none: 0, R7f's cone).
bool r7_parse_shell_mode(const std::string& m, PaintSplitSkinParams& p, bool& coarse)
{
    if (m.size() < 4 || m[0] != 's' || !std::isdigit(static_cast<unsigned char>(m[1])))
        return false;
    const size_t us = m.find('_');
    if (us == std::string::npos)
        return false;
    size_t e = us + 1;
    while (e < m.size() && (std::isdigit(static_cast<unsigned char>(m[e])) || m[e] == '.'))
        ++e;
    if (e == us + 1)
        return false;
    p           = r7_shell(std::stod(m.substr(1, us - 1)), std::stod(m.substr(us + 1, e - us - 1)));
    p.taper_out = m.find('o', e) != std::string::npos;
    coarse      = m.find('c', e) != std::string::npos;
    if (const size_t k = m.find('k', e); k != std::string::npos && k + 1 < m.size())
        p.key_depth = std::stod(m.substr(k + 1));
    return true;
}

// A cut surface's shape: its area, its edge-connected pieces, how much of it lies in pieces under 5 % of the largest (the
// flaps and slivers a ragged cut shows), its open edges' length, and its triangles thinner than 5 degrees.
struct R7CutStats
{
    double area{ 0. }, small_area{ 0. }, open_len{ 0. };
    size_t comps{ 0 }, small_comps{ 0 }, thin{ 0 }, tris{ 0 };
};
std::ostream& operator<<(std::ostream& os, const R7CutStats& c)
{
    os << c.tris << " tris, " << c.area << " mm2 in " << c.comps << " piece(s), " << c.small_comps << " small (" << c.small_area << " mm2), open edges "
       << c.open_len << " mm, " << c.thin << " tris under 5 deg";
    return os;
}
R7CutStats r7_cut_stats(const indexed_triangle_set& its)
{
    R7CutStats out;
    out.tris = its.indices.size();
    std::map<std::pair<int, int>, std::vector<int>> edges;
    for (size_t f = 0; f < its.indices.size(); ++f)
        for (int k = 0; k < 3; ++k) {
            const int a = its.indices[f][k], b = its.indices[f][(k + 1) % 3];
            edges[{ std::min(a, b), std::max(a, b) }].push_back(int(f));
        }
    std::vector<int> parent(its.indices.size());
    for (size_t f = 0; f < parent.size(); ++f)
        parent[f] = int(f);
    auto find = [&parent](int x) {
        // Iterative (a big cut surface chains deep enough to overflow the stack recursively).
        while (parent[size_t(x)] != x)
            x = parent[size_t(x)] = parent[size_t(parent[size_t(x)])];
        return x;
    };
    for (const auto& [e, fs] : edges) {
        if (fs.size() == 1)
            out.open_len += (its.vertices[size_t(e.first)] - its.vertices[size_t(e.second)]).cast<double>().norm();
        for (size_t k = 1; k < fs.size(); ++k)
            parent[size_t(find(fs[k]))] = find(fs[0]);
    }
    std::map<int, double> comp_area;
    for (size_t f = 0; f < its.indices.size(); ++f) {
        const Vec3d  a = its.vertices[its.indices[f][0]].cast<double>(), b = its.vertices[its.indices[f][1]].cast<double>(),
                     c = its.vertices[its.indices[f][2]].cast<double>();
        const double ar = 0.5 * (b - a).cross(c - a).norm();
        out.area += ar;
        comp_area[find(int(f))] += ar;
        double amin = 180.;
        for (int k = 0; k < 3; ++k) {
            const Vec3d p0 = k == 0 ? a : k == 1 ? b : c, p1 = k == 0 ? b : k == 1 ? c : a, p2 = k == 0 ? c : k == 1 ? a : b;
            const double l1 = (p1 - p0).norm(), l2 = (p2 - p0).norm();
            if (l1 > 0. && l2 > 0.)
                amin = std::min(amin, std::acos(std::clamp((p1 - p0).dot(p2 - p0) / (l1 * l2), -1., 1.)) * 180. / R7_PI);
        }
        out.thin += amin < 5.;
    }
    double big = 0.;
    for (const auto& [c, ar] : comp_area)
        big = std::max(big, ar);
    out.comps = comp_area.size();
    for (const auto& [c, ar] : comp_area)
        if (ar < 0.05 * big)
            ++out.small_comps, out.small_area += ar;
    return out;
}

void r7_measure(const std::string& name, const indexed_triangle_set& mesh, const PaintSplitRegion& r, int comp, const char* dump)
{
    const PaintSplitPart part = paint_split_prepare_part(mesh);
    if (!part.ok) {
        WARN(name << ": the part could not be prepared");
        return;
    }
    WARN(name << ": " << r.loops[size_t(comp)].size() << " edge(s), area " << r.area[size_t(comp)] << " mm2");
    auto run = [&](const std::string& what, const PaintSplitClaim& c, double secs, const std::vector<Vec3d>* skip) {
        if (c.mesh.indices.empty()) {
            WARN("  " << what << ": no cutter (" << paint_split_error_message(c.error) << ")");
            return;
        }
        const indexed_triangle_set w = r7_walls(part.mesh, c);
        WARN("  " << what << " (" << secs << " s): " << r7_wall(w, skip));
        if (dump != nullptr && *dump != 0) {
            std::string fn = name + "_" + what;
            std::replace_if(fn.begin(), fn.end(), [](char ch) { return !std::isalnum(static_cast<unsigned char>(ch)); }, '_');
            r7_dump_obj(std::string(dump) + "/" + fn + ".obj", w);
        }
    };
    auto timed = [&](const PaintSplitSkinParams& p, double& secs) {
        const auto      t0 = std::chrono::steady_clock::now();
        PaintSplitClaim c  = paint_split_nearest_cutter(part, r, comp, p);
        secs               = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        return c;
    };
    double secs = 0.;
    {
        const PaintSplitClaim c = timed(PaintSplitSkinParams(), secs);
        run("nearest default", c, secs, nullptr);
    }
    {
        PaintSplitSkinParams p;
        p.voxel                 = 0.3;
        const PaintSplitClaim c = timed(p, secs);
        run("nearest voxel 0.3", c, secs, nullptr);
    }
    {
        PaintSplitSkinParams p;
        p.smoothing             = 1.;
        p.skin_smoothing        = 1.;
        const PaintSplitClaim c = timed(p, secs);
        run("nearest smoothing 1+1", c, secs, nullptr);
    }
    {
        PaintSplitSkinParams p;
        p.smoothing             = 0.;
        p.skin_smoothing        = 0.;
        const PaintSplitClaim c = timed(p, secs);
        run("nearest smoothing 0", c, secs, nullptr);
    }
    // The draw cut from the region's main edge (a reference wall only: Follow paint with these cutters parted one of
    // six Grinch regions, design 8).
    if (!r.loops[size_t(comp)].empty()) {
        const auto           t0 = std::chrono::steady_clock::now();
        PaintSplitClaim      c;
        c.mesh = r7_draw_cut_cutter(part.mesh, r.loops[size_t(comp)][0]);
        if (c.mesh.indices.empty())
            WARN("  draw cut: no solid (the band folds or the core inset passes its centre)");
        secs   = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        run("draw cut edge 1", c, secs, nullptr);
    }
    for (const double taper : { 0., 40. }) {
        const PaintSplitClaim c = timed(r7_shell(3., taper), secs);
        run("shell 3 mm taper " + std::to_string(int(taper)), c, secs, nullptr);
    }
}

} // namespace

TEST_CASE("Paint split R7: cut-wall smoothness on the owner's models", "[.][PaintSplitSmoothness]")
{
    const char* dump = std::getenv("PAINT_SPLIT_DUMP");
    {
        // The synthetic badge, as a reference row.
        const R7Badge b = r7_badge();
        r7_measure("badge", b.mesh, b.region, 0, dump);
    }
    if (const char* path = std::getenv("PAINT_SPLIT_BUNNY"); path != nullptr && *path != 0) {
        DynamicPrintConfig        config;
        ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::Enable };
        Model model = Model::read_from_file(path, &config, &ctxt, LoadStrategy::LoadModel | LoadStrategy::Silence);
        REQUIRE(!model.objects.empty());
        const ModelVolume* mv = model.objects.front()->volumes.front();
        indexed_triangle_set its = mv->mesh().its;
        // One-sided patches round the extreme points along +-X and +-Y (a face, a flank): within 30 % of the part's
        // size of the extreme point, facing that way.
        BoundingBoxf3 bb;
        for (const Vec3f& v : its.vertices)
            bb.merge(v.cast<double>());
        const double size = bb.size().norm();
        for (const Vec3d& d : std::vector<Vec3d>{ Vec3d::UnitX(), Vec3d(-Vec3d::UnitX()), Vec3d::UnitY(), Vec3d(-Vec3d::UnitY()) }) {
            Vec3d  ext = Vec3d::Zero();
            double best = -std::numeric_limits<double>::max();
            for (const Vec3f& v : its.vertices)
                if (v.cast<double>().dot(d) > best)
                    best = v.cast<double>().dot(d), ext = v.cast<double>();
            const PaintSplitRegion r = paint_split_region(its, r7_mask_where(its, [&](int i, const Vec3d& g) {
                return (g - ext).norm() < 0.15 * size && its_face_normal(its, i).cast<double>().dot(d) > 0.2;
            }));
            if (r.error != PaintSplitError::None || r.num_components() == 0)
                continue;
            int comp = 0;
            for (int c = 1; c < int(r.num_components()); ++c)
                if (r.area[size_t(c)] > r.area[size_t(comp)])
                    comp = c;
            r7_measure("bunny " + std::string(d.x() > 0.5 ? "+X" : d.x() < -0.5 ? "-X" : d.y() > 0.5 ? "+Y" : "-Y"), its, r, comp, dump);
        }
    }
    const char* path = std::getenv("PAINT_SPLIT_GRINCH");
    if (path == nullptr || *path == 0)
        return;
    DynamicPrintConfig        config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::Enable };
    Model                     model = Model::read_from_file(path, &config, &ctxt, LoadStrategy::LoadModel | LoadStrategy::Silence);
    const ModelVolume*        mv    = nullptr;
    for (const ModelObject* o : model.objects)
        for (const ModelVolume* v : o->volumes)
            if (v->is_model_part() && !v->mmu_segmentation_facets.empty() && (mv == nullptr || v->mesh().its.indices.size() > mv->mesh().its.indices.size()))
                mv = v;
    REQUIRE(mv != nullptr);
    const TriangleMesh&                           tm    = mv->mesh();
    const TriangleSelector::TriangleSplittingData paint = mv->mmu_segmentation_facets.get_data();
    TriangleSelector sel(tm);
    sel.deserialize(paint, true);
    std::vector<char> covered(tm.its.indices.size(), 0);
    int               n = 0;
    for (size_t s = 1; s < paint.used_states.size() && n < 12; ++s) {
        if (!paint.used_states[s])
            continue;
        std::vector<int>           src;
        const indexed_triangle_set leaves = sel.get_facets_strict(EnforcerBlockerType(s), &src);
        for (size_t i = 0; i < leaves.indices.size() && n < 12; ++i) {
            if (src[i] < 0 || covered[size_t(src[i])])
                continue;
            const Vec3i32& t    = leaves.indices[i];
            const Vec3f    hit  = (leaves.vertices[t[0]] + leaves.vertices[t[1]] + leaves.vertices[t[2]]) / 3.f;
            const auto     mask = paint_split_pick(tm, paint, TriangleSelector::TriangleSplittingData(), src[i], hit, false);
            {
                TriangleSelector m(tm);
                m.deserialize(mask, true);
                std::vector<int> msrc;
                m.get_facets_strict(EnforcerBlockerType::ENFORCER, &msrc);
                for (int f : msrc)
                    if (f >= 0)
                        covered[size_t(f)] = 1;
            }
            const PaintSplitRegion r = paint_split_region(tm.its, mask);
            if (r.error != PaintSplitError::None || r.num_components() != 1 || r.area[0] < 100. || r.loops[0].empty())
                continue;
            ++n;
            r7_measure("grinch " + std::to_string(n) + " state " + std::to_string(s), tm.its, r, 0, dump);
        }
    }
}

// R7c (by hand): the owner's figure's colour patches cut by each style end to end, the pieces and the rest near them dumped
// as OBJ for offscreen renders. PAINT_SPLIT_GRINCH=<copy of the 3MF>,
// PAINT_SPLIT_DUMP=<dir>; PAINT_SPLIT_SHELL_PICK=<comma list of the listed patch numbers> (none: list only);
// PAINT_SPLIT_SHELL_MODES=<comma list of auto, nearest2, shell, shell0, or s<depth>_<taper>[o][c]: Shell at that
// depth and taper, o = leaning out, c = the coarse Show cut stage (the claim's cut surface only, no Apply)> (default auto,
// nearest2, shell).
TEST_CASE("Paint split R7c: the owner's figure cut by every style, dumped for renders", "[.][PaintSplitShellRender]")
{
    const char* path = std::getenv("PAINT_SPLIT_GRINCH");
    const char* dump = std::getenv("PAINT_SPLIT_DUMP");
    if (path == nullptr || *path == 0) {
        WARN("PAINT_SPLIT_GRINCH not set");
        return;
    }
    auto list_of = [](const char* env, const std::string& dflt) {
        std::vector<std::string> out;
        std::string              s = env != nullptr ? std::string(env) : dflt, cur;
        for (char ch : s + ",")
            if (ch == ',') {
                if (!cur.empty())
                    out.push_back(cur);
                cur.clear();
            } else
                cur += ch;
        return out;
    };
    const std::vector<std::string> picks = list_of(std::getenv("PAINT_SPLIT_SHELL_PICK"), "");
    const std::vector<std::string> modes = list_of(std::getenv("PAINT_SPLIT_SHELL_MODES"), "auto,nearest2,shell");
    DynamicPrintConfig        config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::Enable };
    Model                     model = Model::read_from_file(path, &config, &ctxt, LoadStrategy::LoadModel | LoadStrategy::Silence);
    const ModelVolume*        mv    = nullptr;
    const ModelObject*        mo    = nullptr;
    for (const ModelObject* o : model.objects)
        for (const ModelVolume* v : o->volumes)
            if (v->is_model_part() && !v->mmu_segmentation_facets.empty() && (mv == nullptr || v->mesh().its.indices.size() > mv->mesh().its.indices.size()))
                mv = v, mo = o;
    REQUIRE(mv != nullptr);
    // In the cut frame as the gizmo cuts it: the instance's scale and rotation (the owner's figure is scaled 2.28x).
    TriangleMesh tm = mv->mesh();
    tm.transform(mo->instances.front()->get_transformation().get_matrix_no_offset() * mv->get_matrix(), true);
    WARN("instance scale " << mo->instances.front()->get_transformation().get_scaling_factor().transpose());
    const TriangleSelector::TriangleSplittingData paint = mv->mmu_segmentation_facets.get_data();
    const PaintSplitPart                          part  = paint_split_prepare_part(tm.its);
    REQUIRE(part.ok);
    TriangleSelector sel(tm);
    sel.deserialize(paint, true);
    std::vector<char> covered(tm.its.indices.size(), 0);
    int               n = 0;
    // PAINT_SPLIT_SHELL_PAIR=a,b: the two listed patches' facets as ONE region, cut in one pass in both orders (the later
    // component's claim excludes the earlier one's territory, as "Select every colour" cuts them).
    const std::vector<std::string> pair = list_of(std::getenv("PAINT_SPLIT_SHELL_PAIR"), "");
    std::vector<std::vector<int>>  pair_facets(pair.size());
    auto crop = [](const indexed_triangle_set& its, const BoundingBoxf3& box) {
        indexed_triangle_set out;
        std::vector<int>     remap(its.vertices.size(), -1);
        for (const Vec3i32& t : its.indices) {
            bool in = false;
            for (int k = 0; k < 3; ++k)
                in |= box.contains(its.vertices[t[k]].cast<double>());
            if (!in)
                continue;
            Vec3i32 nt;
            for (int k = 0; k < 3; ++k) {
                int& r = remap[size_t(t[k])];
                if (r < 0)
                    r = int(out.vertices.size()), out.vertices.push_back(its.vertices[t[k]]);
                nt[k] = r;
            }
            out.indices.push_back(nt);
        }
        return out;
    };
    for (size_t s = 1; s < paint.used_states.size(); ++s) {
        if (!paint.used_states[s])
            continue;
        std::vector<int>           src;
        const indexed_triangle_set leaves = sel.get_facets_strict(EnforcerBlockerType(s), &src);
        for (size_t i = 0; i < leaves.indices.size(); ++i) {
            if (src[i] < 0 || covered[size_t(src[i])])
                continue;
            const Vec3i32& t    = leaves.indices[i];
            const Vec3f    hit  = (leaves.vertices[t[0]] + leaves.vertices[t[1]] + leaves.vertices[t[2]]) / 3.f;
            const auto     mask = paint_split_pick(tm, paint, TriangleSelector::TriangleSplittingData(), src[i], hit, false);
            {
                TriangleSelector m(tm);
                m.deserialize(mask, true);
                std::vector<int> msrc;
                m.get_facets_strict(EnforcerBlockerType::ENFORCER, &msrc);
                for (int f : msrc)
                    if (f >= 0)
                        covered[size_t(f)] = 1;
                for (size_t k = 0; k < pair.size(); ++k)
                    if (pair[k] == std::to_string(n + 1))
                        pair_facets[k] = msrc;
            }
            const PaintSplitRegion r = paint_split_region(tm.its, mask);
            if (r.error != PaintSplitError::None || r.num_components() == 0)
                continue;
            int comp = 0;
            for (int c = 1; c < int(r.num_components()); ++c)
                if (r.area[size_t(c)] > r.area[size_t(comp)])
                    comp = c;
            if (r.area[size_t(comp)] < 100.) {
                for (size_t k = 0; k < pair.size(); ++k)
                    if (pair[k] == std::to_string(n + 1))
                        pair_facets[k].clear();
                continue;
            }
            ++n;
            BoundingBoxf3 rb;
            for (size_t f = 0; f < r.surface.indices.size(); ++f)
                if (r.facet_comp[f] == comp)
                    for (int k = 0; k < 3; ++k)
                        rb.merge(r.surface.vertices[r.surface.indices[f][k]].cast<double>());
            WARN("patch " << n << ": state " << s << ", " << r.num_components() << " component(s), area " << r.area[size_t(comp)] << " mm2, bbox "
                          << rb.min.transpose() << " .. " << rb.max.transpose());
            if (std::find(picks.begin(), picks.end(), std::to_string(n)) == picks.end())
                continue;
            if (dump != nullptr && *dump != 0) {
                // The region's skin, for the render's paint overlay.
                indexed_triangle_set sk;
                sk.vertices = r.surface.vertices;
                for (size_t f = 0; f < r.surface.indices.size(); ++f)
                    if (r.facet_comp[f] == comp)
                        sk.indices.push_back(r.surface.indices[f]);
                r7_dump_obj(std::string(dump) + "/patch" + std::to_string(n) + "_paint.obj", sk);
            }
            for (const std::string& mode : modes) {
                PaintSplitSkinParams p;
                bool                 coarse = false;
                if (r7_parse_shell_mode(mode, p, coarse)) {
                    // The Show cut's view of it: the claim (coarse or fine) and its cut surface as the preview draws it.
                    const PaintSplitSkinParams pc = coarse ? paint_split_coarse_params(p) : p;
                    const auto                 t0 = std::chrono::steady_clock::now();
                    const PaintSplitClaim      c  = paint_split_nearest_cutter(part, r, comp, pc);
                    const double               secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                    // As Show cut draws a Shell (R7d): from the booleans.
                    const std::vector<indexed_triangle_set> cs = paint_split_claim_cut_surfaces(part.mesh, { &c }, nullptr, true);
                    const R7CutStats                       st = r7_cut_stats(cs.empty() ? indexed_triangle_set() : cs.front());
                    // The wall's lean: at a wall vertex 0.6-2.4 mm under the skin (d = the nearer skin's distance), L the
                    // farther one's (the paint line's, next to it) gives the sideways run sqrt(L^2 - d^2) over d; positive
                    // under the rest's skin (out), negative under the selection (in). The median over the wall.
                    std::vector<double> leans;
                    {
                        indexed_triangle_set S, U;
                        S.vertices = U.vertices = r.surface.vertices;
                        for (size_t f = 0; f < r.surface.indices.size(); ++f)
                            (r.facet_comp[f] == comp ? S : U).indices.push_back(r.surface.indices[f]);
                        const AABBMesh ts(S), tu(U);
                        if (!cs.empty())
                            for (const Vec3f& v : cs.front().vertices) {
                                const double ds = std::sqrt(ts.squared_distance(v.cast<double>())), du = std::sqrt(tu.squared_distance(v.cast<double>()));
                                const double d = std::min(ds, du), L = std::max(ds, du);
                                if (d < 0.6 || d > 2.4 || L > d + 6.)
                                    continue;
                                leans.push_back((du < ds ? 1. : -1.) * std::sqrt(std::max(0., L * L - d * d)) / d);
                            }
                        std::sort(leans.begin(), leans.end());
                    }
                    WARN("  " << mode << " preview (" << secs << " s, voxel " << c.stats.voxel << "): claim " << c.mesh.indices.size() << " tris, cores "
                              << c.stats.shell_cores << " filled " << c.stats.shell_cores_filled << "; cut surface " << st << "; wall lean median "
                              << (leans.empty() ? 0. : leans[leans.size() / 2]) << " over " << leans.size() << " vertices");
                    if (dump != nullptr && *dump != 0 && !cs.empty())
                        r7_dump_obj(std::string(dump) + "/patch" + std::to_string(n) + "_" + mode + "_cut.obj", cs.front());
                    if (coarse)
                        continue;
                } else if (mode == "nearest2")
                    p.depth = 2.;
                else if (mode == "shell")
                    p = r7_shell();
                else if (mode == "shell0")
                    p = r7_shell(2., 10., 0.);
                else if (mode == "nearest0t")
                    p.taper_pct = 10.;
                else if (mode == "nearest2t")
                    p.depth = 2., p.taper_pct = 10.;
                else if (mode != "auto")
                    continue;
                const auto                  t0 = std::chrono::steady_clock::now();
                const PaintSplitMultiPieces m  = paint_split_assign_nearest_multi(part.mesh, r, { comp }, p);
                const double                secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                if (!m.ok() || m.pieces.empty()) {
                    WARN("  " << mode << ": FAILED (" << paint_split_error_message(m.error) << ")");
                    continue;
                }
                std::ostringstream cores;
                for (double f : m.claims[0].shell_core_floor)
                    cores << " " << f;
                WARN("  " << mode << " (" << secs << " s): piece " << m.piece_volume[0] << " mm3, body " << m.body_volume << ", loose "
                          << m.loose_volume << " (" << m.loose.size() << "), returned " << m.returned_components << ", conserved "
                          << std::abs(m.piece_volume[0] + m.body_volume + m.loose_volume - m.source_volume) / m.source_volume
                          << "; cores " << m.claims[0].shell_cores << " filled "
                          << m.claims[0].shell_cores_filled << " floor shares" << cores.str() << "; claim field " << m.claims[0].field_s
                          << " s, mesh " << m.claims[0].mesh_s << " s, smooth " << m.claims[0].smooth_s << " s, cells " << m.claims[0].cells
                          << ", closure " << m.claims[0].closure << ", cut " << m.times[0].cut << " s");
                if (dump != nullptr && *dump != 0) {
                    BoundingBoxf3 pb;
                    for (const Vec3f& v : m.pieces[0].vertices)
                        pb.merge(v.cast<double>());
                    pb.merge(rb);
                    pb.min -= Vec3d::Constant(10.);
                    pb.max += Vec3d::Constant(10.);
                    const std::string base = std::string(dump) + "/patch" + std::to_string(n) + "_" + mode;
                    r7_dump_obj(base + "_piece.obj", m.pieces[0]);
                    r7_dump_obj(base + "_body.obj", crop(m.body, pb));
                }
            }
        }
    }
    if (pair.size() == 2 && !pair_facets[0].empty() && !pair_facets[1].empty()) {
        std::set<int> a(pair_facets[0].begin(), pair_facets[0].end()), b(pair_facets[1].begin(), pair_facets[1].end());
        const PaintSplitRegion r = paint_split_region(tm.its, r7_mask_where(tm.its, [&](int f, const Vec3d&) { return a.count(f) || b.count(f); }));
        REQUIRE(r.error == PaintSplitError::None);
        // The two biggest components (the patches; facet-level masks can add crumbs).
        std::vector<int> big;
        for (int c = 0; c < int(r.num_components()); ++c)
            big.push_back(c);
        std::sort(big.begin(), big.end(), [&r](int x, int y) { return r.area[size_t(x)] > r.area[size_t(y)]; });
        if (big.size() >= 2) {
            for (const std::vector<int>& order : { std::vector<int>{ big[0], big[1] }, std::vector<int>{ big[1], big[0] } }) {
                const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(part.mesh, r, order, r7_shell());
                if (!m.ok()) {
                    WARN("  pair: FAILED (" << paint_split_error_message(m.error) << ")");
                    continue;
                }
                for (size_t k = 0; k < order.size(); ++k) {
                    std::ostringstream cores;
                    for (double f : m.claims[k].shell_core_floor)
                        cores << " " << f;
                    WARN("  pair pass, " << (k == 0 ? "first" : "second") << ": component of " << r.area[size_t(order[k])] << " mm2, piece "
                                         << m.piece_volume[k] << " mm3, cores " << m.claims[k].shell_cores << " filled "
                                         << m.claims[k].shell_cores_filled << " floor shares" << cores.str());
                }
            }
        }
    }
}

TEST_CASE("Paint split R7d: a rod in a funnel (a 45 degree crease) comes off solid and clean at every taper", "[PaintSplit][PaintSplitR7]")
{
    // A disc (radius 20) whose top falls as a funnel at 45 degrees to a rod (radius 4, up to z 35) standing in it: the
    // owner's legs in the sack, where the paint line runs along a crease tighter than 90 degrees (the tie wedge).
    std::vector<std::pair<double, double>> prof{ { 20., 0. }, { 20., 26. } };
    for (int j = 1; j <= 32; ++j)
        prof.emplace_back(20. - 0.5 * double(j), 26. - 0.5 * double(j));
    for (int j = 1; j <= 50; ++j)
        prof.emplace_back(4., 10. + 25. * double(j) / 50.);
    const indexed_triangle_set rod = r7_revolve(prof, 96);
    const PaintSplitRegion     r   = paint_split_region(rod, r7_mask_where(rod, [](int, const Vec3d& g) { return g.z() > 10.1 && std::hypot(g.x(), g.y()) < 4.05; }));
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() == 1);
    const PaintSplitPart part = paint_split_prepare_part(rod);
    REQUIRE(part.ok);
    const double rod_volume = R7_PI * 16. * 25.;
    // (R7h: 7 and 20 % are R7d's 15 and 40 %, 8 and 22 degrees. At 40 %, now 40 degrees, the crease leaves crumbs on the
    // cut face, about 13 % of it: a known limit of steep leans in a tight crease.)
    // R7h: and at the shipped Key depth (6 mm) up to 35 %, the top of the owner's range.
    struct Case { double taper, key; };
    for (const Case cs_ : { Case{ 0., 0. }, Case{ 7., 0. }, Case{ 20., 0. }, Case{ 0., 6. }, Case{ 20., 6. }, Case{ 35., 6. } })
        for (const bool coarse : { false, true }) {
            const double taper = cs_.taper;
            PaintSplitSkinParams p = r7_shell(3., taper);
            p.key_depth            = cs_.key;
            if (coarse)
                p = paint_split_coarse_params(p);
            CAPTURE(taper, cs_.key, coarse);
            const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(rod, r, { 0 }, p);
            REQUIRE(m.ok());
            r7_require_closed(m.pieces[0]);
            r7_require_closed(m.body);
            CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-6));
            CHECK(m.claims[0].shell_cores_filled == 1);
            CAPTURE(m.piece_volume[0], m.loose_volume, m.claims[0].shell_core_floor);
            CHECK(m.piece_volume[0] > 0.85 * rod_volume);
            CHECK(m.piece_volume[0] < 1.1 * rod_volume);
            CHECK(m.loose_volume < 1.);
            // The cut face as Show cut draws it: one piece, no flaps or slivers beside it.
            const PaintSplitClaim                   claim = paint_split_nearest_cutter(part, r, 0, p);
            // (Show cut draws a Shell's walls exactly, from the booleans; the centroid test is printed for comparison.)
            const std::vector<indexed_triangle_set> cs    = paint_split_claim_cut_surfaces(part.mesh, { &claim });
            REQUIRE(cs.size() == 1);
            const R7CutStats st = r7_cut_stats(cs[0]);
            // As Apply cuts it (the booleans), for comparison.
            const std::vector<indexed_triangle_set> cx = paint_split_claim_cut_surfaces(part.mesh, { &claim }, nullptr, true);
            REQUIRE(cx.size() == 1);
            const R7CutStats sx = r7_cut_stats(cx[0]);
            CAPTURE(sx);
            WARN("funnel taper " << taper << " key " << cs_.key << (coarse ? " coarse" : "") << ": piece " << m.piece_volume[0] << " mm3, core share "
                                 << (m.claims[0].shell_core_floor.empty() ? -1. : m.claims[0].shell_core_floor[0]) << "; centroid cut surface " << st
                                 << "; exact (Show cut) " << sx);
            // One wall across the leg's foot (the disc where it meets the funnel), no flaps: crumbs under 1 % of it at most.
            // R7h known limit: at Key depth 6 and 35 % (35 degrees) this 45 degree crease leaves crumbs of about 8 % (fine)
            // and 3 % (coarse) of the cut face; held under 12 % so it cannot grow unnoticed.
            CHECK(sx.small_area < (cs_.key > 0. && taper >= 35. ? 0.12 : 0.01) * sx.area);
            CHECK(sx.area > 0.8 * R7_PI * 16.);
            CHECK(sx.area < 1.5 * R7_PI * 16.);
            if (const char* dump = std::getenv("PAINT_SPLIT_DUMP"); dump != nullptr && *dump != 0) {
                const std::string base = std::string(dump) + "/funnel_t" + std::to_string(int(taper)) + "k" + std::to_string(int(cs_.key)) + (coarse ? "c" : "");
                r7_dump_obj(base + "_cut.obj", cs[0]);
                if (!cx.empty())
                    r7_dump_obj(base + "_cutx.obj", cx[0]);
                r7_dump_obj(base + "_piece.obj", m.pieces[0]);
                r7_dump_obj(base + "_body.obj", m.body);
            }
        }
}

namespace {
// R7e: a piece's skin against the selection: the area of its facets from the source on the selected skin, and on the rest.
struct R7SkinShare
{
    double on_s{ 0. }, on_u{ 0. }, area_s{ 0. };
};
R7SkinShare r7_skin_share(const PaintSplitRegion& r, int comp, const indexed_triangle_set& piece, const std::vector<uint8_t>& from_source)
{
    R7SkinShare          out;
    indexed_triangle_set S, U;
    S.vertices = U.vertices = r.surface.vertices;
    for (size_t f = 0; f < r.surface.indices.size(); ++f) {
        (r.facet_comp[f] == comp ? S : U).indices.push_back(r.surface.indices[f]);
        if (r.facet_comp[f] == comp) {
            const Vec3i32& t = r.surface.indices[f];
            out.area_s += 0.5 * double((r.surface.vertices[t[1]] - r.surface.vertices[t[0]]).cross(r.surface.vertices[t[2]] - r.surface.vertices[t[0]]).norm());
        }
    }
    const AABBMesh ts(S), tu(U);
    for (size_t f = 0; f < piece.indices.size(); ++f) {
        if (f >= from_source.size() || !from_source[f])
            continue;
        const Vec3i32& t = piece.indices[f];
        const Vec3d    a = piece.vertices[t[0]].cast<double>(), b = piece.vertices[t[1]].cast<double>(), c = piece.vertices[t[2]].cast<double>();
        const double   ar = 0.5 * (b - a).cross(c - a).norm();
        const Vec3d    g  = (a + b + c) / 3.;
        (ts.squared_distance(g) <= tu.squared_distance(g) ? out.on_s : out.on_u) += ar;
    }
    return out;
}
} // namespace

TEST_CASE("Paint split R7e: a leg on a foot (a square crease) at the owner's settings: a clean wall that leans as asked", "[PaintSplit][PaintSplitR7]")
{
    // A rod (radius 4, 25 mm) standing on a disc (radius 15, 10 mm): the ankle, a 90 degree crease, the rod painted above it.
    std::vector<std::pair<double, double>> prof{ { 15., 0. }, { 15., 10. } };
    for (int j = 0; j <= 50; ++j)
        prof.emplace_back(4., 10. + 25. * double(j) / 50.);
    const indexed_triangle_set leg = r7_revolve(prof, 96);
    const PaintSplitRegion     r   = paint_split_region(leg, r7_mask_where(leg, [](int, const Vec3d& g) { return g.z() > 10.1 && std::hypot(g.x(), g.y()) < 4.5; }));
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() == 1);
    const PaintSplitPart part = paint_split_prepare_part(leg);
    REQUIRE(part.ok);
    const double rod_volume = R7_PI * 16. * 25.;
    double       volume_0[2] = { -1., -1. }; // fine, coarse
    struct Case { double taper; bool out; };
    for (const Case c : { Case{ 0., false }, Case{ 0., true }, Case{ 35., false }, Case{ 35., true } })
        for (const bool coarse : { false, true }) {
            PaintSplitSkinParams p = r7_shell(0.2, c.taper);
            p.taper_out            = c.out;
            if (coarse)
                p = paint_split_coarse_params(p);
            CAPTURE(c.taper, c.out, coarse);
            const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(leg, r, { 0 }, p);
            REQUIRE(m.ok());
            REQUIRE(m.pieces.size() == 1);
            if (const char* dump = std::getenv("PAINT_SPLIT_DUMP"); dump != nullptr && *dump != 0) {
                const std::string base = std::string(dump) + "/leg_t" + std::to_string(int(c.taper)) + (c.out ? "o" : "") + (coarse ? "c" : "");
                r7_dump_obj(base + "_piece.obj", m.pieces[0]);
                r7_dump_obj(base + "_claim.obj", paint_split_nearest_cutter(part, r, 0, p).mesh);
            }
            r7_require_closed(m.pieces[0]);
            r7_require_closed(m.body);
            CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-6));
            CHECK(m.loose_volume < 0.01);
            // The leg comes off solid, its end a cone of 4 x taper high: hollow leaning in (the foot keeps a plug), pointed
            // leaning out.
            CHECK(m.claims[0].shell_cores_filled == 1);
            const double cone = R7_PI * 16. * 4. * r7_tan(c.taper) / 3.;
            CAPTURE(m.piece_volume[0], m.claims[0].shell_core_floor);
            CHECK_THAT(m.piece_volume[0], WithinRel(rod_volume + (c.out ? cone : -cone), 0.01));
            if (c.taper == 0.) {
                // Straight: In and Out are the same cut, coarse or fine.
                if (volume_0[coarse] < 0.)
                    volume_0[coarse] = m.piece_volume[0];
                CHECK_THAT(m.piece_volume[0], WithinRel(volume_0[coarse], 1e-9));
            }
            // The whole painted skin and none of the foot's.
            const R7SkinShare sk = r7_skin_share(r, 0, m.pieces[0], m.pieces_from_source[0]);
            CAPTURE(sk.on_s, sk.on_u, sk.area_s);
            // (Coarse: the preview's 1.2 mm voxel misses a little of the painted skin under a 0.2 mm floor; a filled core
            // has that skin, but as the core's copy of the facets, not the source's, so it counts here as missing.)
            CHECK(sk.on_s > (coarse ? 0.97 : 0.99) * sk.area_s);
            CHECK(sk.on_u < 0.5);
            // The end's shape: the piece's lowest point on the axis against 3.6 mm out (vertical lines through them).
            auto lowest = [&m](double x) {
                double z = 1e9;
                for (const Vec3i32& t : m.pieces[0].indices) {
                    const Vec3d a = m.pieces[0].vertices[t[0]].cast<double>(), b = m.pieces[0].vertices[t[1]].cast<double>(),
                                cc = m.pieces[0].vertices[t[2]].cast<double>();
                    const double den = (b.y() - cc.y()) * (a.x() - cc.x()) + (cc.x() - b.x()) * (a.y() - cc.y());
                    if (std::abs(den) < 1e-12)
                        continue;
                    const double l0 = ((b.y() - cc.y()) * (x - cc.x()) + (cc.x() - b.x()) * (0.01 - cc.y())) / den;
                    const double l1 = ((cc.y() - a.y()) * (x - cc.x()) + (a.x() - cc.x()) * (0.01 - cc.y())) / den;
                    const double l2 = 1. - l0 - l1;
                    if (l0 < -1e-9 || l1 < -1e-9 || l2 < -1e-9) // on an edge: either side, not neither
                        continue;
                    z = std::min(z, l0 * a.z() + l1 * b.z() + l2 * cc.z());
                }
                return z;
            };
            const double z_axis = lowest(0.01), z_rim = lowest(3.6);
            CAPTURE(z_axis, z_rim);
            CHECK(std::abs(z_rim - 10. - (c.out ? -1. : 1.) * 0.4 * r7_tan(c.taper)) < 0.1);
            CHECK(std::abs((z_axis - z_rim) - (c.out ? -1. : 1.) * 4. * r7_tan(c.taper)) < std::max(0.35, 0.15 * 4. * r7_tan(c.taper)));
            // Show cut: the wall across the leg's foot only, one piece, no crumbs (no floor: the leg is solid anyway).
            const PaintSplitClaim                   claim = paint_split_nearest_cutter(part, r, 0, p);
            const std::vector<indexed_triangle_set> cs    = paint_split_claim_cut_surfaces(part.mesh, { &claim }, nullptr, true);
            REQUIRE(cs.size() == 1);
            if (const char* dump = std::getenv("PAINT_SPLIT_DUMP"); dump != nullptr && *dump != 0 && !coarse)
                r7_dump_obj(std::string(dump) + "/funnel_t" + std::to_string(int(c.taper)) + (c.out ? "o" : "") + "_cut.obj", cs[0]);
            const R7CutStats st = r7_cut_stats(cs[0]);
            CAPTURE(st);
            // The cap's cone, plus the wall's own band round the rim between the skin and the cap's feet (measured
            // 2.6 mm2 at every taper: the cap starts past the wall's length, not at the skin).
            const double slant = R7_PI * 4. * std::hypot(4., 4. * r7_tan(c.taper)) + 2.6;
            CHECK(st.small_area < 0.01 * st.area);
            CHECK_THAT(st.area, WithinRel(slant, 0.05));
        }
}

TEST_CASE("Paint split R7e: Depth 0.2 under a painted badge keeps the whole paint, and Show cut draws the wall ring, not the floor", "[PaintSplit][PaintSplitR7]")
{
    const R7Plate        pl   = r7_plate();
    const PaintSplitPart part = paint_split_prepare_part(pl.mesh);
    REQUIRE(part.ok);
    for (const bool coarse : { false, true })
        for (const double taper : { 0., 35. }) {
            PaintSplitSkinParams p = r7_shell(0.2, taper);
            if (coarse)
                p = paint_split_coarse_params(p);
            CAPTURE(coarse, taper);
            const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(pl.mesh, pl.region, { 0 }, p);
            REQUIRE(m.ok());
            r7_require_closed(m.pieces[0]);
            CHECK(m.claims[0].shell_cores_filled == 0);
            const R7SkinShare sk = r7_skin_share(pl.region, 0, m.pieces[0], m.pieces_from_source[0]);
            CAPTURE(sk.on_s, sk.on_u, sk.area_s, m.piece_volume[0]);
            CHECK(sk.on_s > 0.995 * sk.area_s);
            CHECK(sk.on_u < 0.2);
            // 0.2 mm under 201 mm2 of paint.
            CHECK_THAT(m.piece_volume[0], WithinRel(R7_PI * 64. * 0.2, 0.15));
            const PaintSplitClaim                   claim = paint_split_nearest_cutter(part, pl.region, 0, p);
            const std::vector<indexed_triangle_set> cs    = paint_split_claim_cut_surfaces(part.mesh, { &claim }, nullptr, true);
            REQUIRE(cs.size() == 1);
            const R7CutStats st = r7_cut_stats(cs[0]);
            CAPTURE(st);
            // The ring 0.2 mm deep round the badge (to a little past the floor), not the 201 mm2 floor.
            CHECK(st.area > 2. * R7_PI * 8. * 0.15);
            CHECK(st.area < 2. * R7_PI * 8. * 0.6);
            CHECK(st.small_comps == 0);
        }
}

namespace {
// R7f: a C-shaped rod (an annular sector of 270 degrees, radii 3 and 10, open towards -x) from z 0 to 35 with a ring of
// vertices every millimetre, so the line z 10 is a shared paint loop between the part above and the part below. Seen
// along z its loop is not star-shaped round its centre (that lies in the hole), so the Shell closes it with the
// projected cap, not the fan.
// `wave`: the outer arc's radius ripples by this much (12 ripples round), so at Depth 2 the walls' feet off its crests
// cross over each other.
indexed_triangle_set r7_c_rod(double wave = 0.)
{
    const int    K = wave > 0. ? 216 : 54, rings = 36;
    const double ro = 10., ri = 3., a0 = -0.75 * R7_PI, a1 = 0.75 * R7_PI;
    // The outline, counter-clockwise: the outer arc forwards, the inner arc back.
    std::vector<Vec2d> ol;
    for (int i = 0; i <= K; ++i) {
        const double a = a0 + (a1 - a0) * double(i) / double(K);
        const double r = ro + wave * std::cos(12. * a);
        ol.emplace_back(r * std::cos(a), r * std::sin(a));
    }
    for (int i = K; i >= 0; --i) {
        const double a = a0 + (a1 - a0) * double(i) / double(K);
        ol.emplace_back(ri * std::cos(a), ri * std::sin(a));
    }
    const int            m = int(ol.size());
    indexed_triangle_set its;
    for (int j = 0; j < rings; ++j)
        for (const Vec2d& p : ol)
            its.vertices.emplace_back(float(p.x()), float(p.y()), float(j));
    auto id = [m](int i, int j) { return j * m + (i % m); };
    for (int j = 0; j + 1 < rings; ++j)
        for (int i = 0; i < m; ++i) {
            its.indices.emplace_back(id(i, j), id(i + 1, j), id(i + 1, j + 1));
            its.indices.emplace_back(id(i, j), id(i + 1, j + 1), id(i, j + 1));
        }
    // The ends: strips between the outer arc (i) and the inner arc (m - 1 - i).
    for (int i = 0; i < K; ++i) {
        const int o0 = i, o1 = i + 1, n0 = m - 1 - i, n1 = m - 2 - i;
        its.indices.emplace_back(id(o0, 0), id(n1, 0), id(o1, 0));
        its.indices.emplace_back(id(o0, 0), id(n0, 0), id(n1, 0));
        const int t = rings - 1;
        its.indices.emplace_back(id(o0, t), id(o1, t), id(n1, t));
        its.indices.emplace_back(id(o0, t), id(n1, t), id(n0, t));
    }
    return its;
}

// The lowest z of a closed mesh on the vertical line through (x, y).
double r7_lowest(const indexed_triangle_set& its, double x, double y)
{
    double z = 1e9;
    for (const Vec3i32& t : its.indices) {
        const Vec3d  a = its.vertices[t[0]].cast<double>(), b = its.vertices[t[1]].cast<double>(), c = its.vertices[t[2]].cast<double>();
        const double den = (b.y() - c.y()) * (a.x() - c.x()) + (c.x() - b.x()) * (a.y() - c.y());
        if (std::abs(den) < 1e-12)
            continue;
        const double l0 = ((b.y() - c.y()) * (x - c.x()) + (c.x() - b.x()) * (y - c.y())) / den;
        const double l1 = ((c.y() - a.y()) * (x - c.x()) + (a.x() - c.x()) * (y - c.y())) / den;
        const double l2 = 1. - l0 - l1;
        if (l0 < -1e-9 || l1 < -1e-9 || l2 < -1e-9) // on an edge: either side, not neither
            continue;
        z = std::min(z, l0 * a.z() + l1 * b.z() + l2 * c.z());
    }
    return z;
}
} // namespace

// The owner's psr7c hand test (2026-12-05): where the foot meets the sack the cut went into the sack whether the lean was
// In or Out. That loop's cap was the projected one, flat at every taper. In leans the cut into the selected piece, Out
// into its neighbour, whichever side of the shared loop is selected.
TEST_CASE("Paint split R7f: In and Out lean a non-round leg's cap opposite ways, on either side of a shared loop", "[PaintSplit][PaintSplitR7]")
{
    const indexed_triangle_set rod = r7_c_rod();
    r7_require_closed(rod);
    const double area  = 0.75 * R7_PI * (100. - 9.); // the C's cross-section
    const double taper = 35.;
    // The roof over a strip 7 mm wide: tan x its mean distance from the edge (7 / 4), over the cross-section.
    const double roof_vol = area * 1.75 * r7_tan(taper);
    for (const bool above : { true, false }) {
        // The selection: the rod above the loop (the leg), or below it (the foot); the other side is the rest.
        const PaintSplitRegion r = paint_split_region(rod, r7_mask_where(rod, [above](int, const Vec3d& g) { return above ? g.z() > 10. : g.z() < 10.; }));
        REQUIRE(r.error == PaintSplitError::None);
        REQUIRE(r.num_components() == 1);
        REQUIRE(r.loops[0].size() == 1);
        double vol[3] = { 0., 0., 0. }; // straight, In, Out
        for (int k = 0; k < 3; ++k) {
            PaintSplitSkinParams p = r7_shell(0.2, k == 0 ? 0. : taper);
            p.taper_out            = k == 2;
            CAPTURE(above, k);
            const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(rod, r, { 0 }, p);
            REQUIRE(m.ok());
            REQUIRE(m.pieces.size() == 1);
            r7_require_closed(m.pieces[0]);
            r7_require_closed(m.body);
            CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-6));
            CHECK(m.claims[0].shell_cores_filled == 1);
            CHECK(m.claims[0].shell_caps == 1);
            vol[k] = m.piece_volume[0];
            if (above) {
                // Mid-arm (3.5 mm from both edges): the piece's end lies above the loop leaning in, below it leaning out.
                const double z   = r7_lowest(m.pieces[0], 6.5, 0.01);
                const double ris = 3.5 * r7_tan(taper);
                CAPTURE(z);
                if (k == 1)
                    CHECK(z > 10. + 0.4 * ris);
                else if (k == 2)
                    CHECK(z < 10. - 0.4 * ris);
                else
                    CHECK(std::abs(z - 10.) < 0.4);
            }
            if (const char* dump = std::getenv("PAINT_SPLIT_DUMP"); dump != nullptr && *dump != 0) {
                const std::string base = std::string(dump) + "/crod_" + (above ? "leg" : "foot") + (k == 0 ? "_t0" : k == 1 ? "_in" : "_out");
                r7_dump_obj(base + "_piece.obj", m.pieces[0]);
                r7_dump_obj(base + "_body.obj", m.body);
            }
        }
        CAPTURE(above, vol[0], vol[1], vol[2], roof_vol);
        // The whole leg (or foot) comes off solid.
        CHECK_THAT(vol[0], WithinRel(area * (above ? 25. : 10.), 0.03));
        // In: smaller than straight; Out: bigger; each by about the roof.
        CHECK(vol[1] < vol[0] - 0.4 * roof_vol);
        CHECK(vol[2] > vol[0] + 0.4 * roof_vol);
        CHECK(vol[1] > vol[0] - 2. * roof_vol);
        CHECK(vol[2] < vol[0] + 2. * roof_vol);
    }
}

// The owner's psr7d hand test (2026-12-05): at the default Depth 2 the Grinch's legs came out a hollow skin open at the
// waist: behind its 2.8 mm walls the legs' core stayed joined to the body past the waist's cap, so it was left. A limb
// painted all round must come off solid at any Depth (the cores are decided behind the Depth 0.2 walls), its loop wavy.
TEST_CASE("Paint split R7f: a limb with a wavy, non-round loop comes off solid at Depth 2, In and Out", "[PaintSplit][PaintSplitR7]")
{
    const double               wave = 1.2;
    const indexed_triangle_set rod  = r7_c_rod(wave);
    r7_require_closed(rod);
    const double area = 0.5 * 1.5 * R7_PI * (100. + 0.5 * wave * wave - 9.);
    const double limb = area * 25.; // above the loop at z 10
    const PaintSplitRegion r = paint_split_region(rod, r7_mask_where(rod, [](int, const Vec3d& g) { return g.z() > 10.; }));
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() == 1);
    for (const double key : { 0., 6. })
    for (const double depth : { 0.2, 2., 3. })
        for (const int k : { 0, 1, 2 }) {
            PaintSplitSkinParams p = r7_shell(depth, k == 0 ? 0. : 10.);
            p.taper_out            = k == 2;
            p.key_depth            = key; // R7h: the shipped Key depth too
            CAPTURE(key, depth, k);
            const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(rod, r, { 0 }, p);
            REQUIRE(m.ok());
            REQUIRE(m.pieces.size() == 1);
            r7_require_closed(m.pieces[0]);
            CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-5)); // float vertices: 2e-6 seen at Depth 3
            CAPTURE(m.piece_volume[0], limb, m.claims[0].shell_caps, m.claims[0].shell_core_floor);
            CHECK(m.claims[0].shell_caps == 1);
            CHECK(m.claims[0].shell_cores_filled == 1);
            // Solid: about the whole limb (a 2 mm skin would be well under half of it).
            CHECK(m.piece_volume[0] > 0.9 * limb);
            CHECK(m.piece_volume[0] < 1.1 * limb);
        }
}

// The owner's psr7e hand test (2026-12-06): In and Out barely differed; the lean was a cone whose offset grows from 0 at
// the paint line, 6-11 degrees at 10-20 %. R7h: a steeper Taper mapping and, where the paint goes round, a Key depth
// band with a flat top. A cylinder (radius 8) painted above z 20 at the shipped settings (Depth 2, Key depth 6, 20 %):
// In and Out lean the wall opposite ways already 1 and 3 mm in from the seam, and the end is a frustum with a flat top.
TEST_CASE("Paint split R7h: a painted limb's Key depth band leans In and Out visibly from the seam", "[PaintSplit][PaintSplitR7]")
{
    std::vector<std::pair<double, double>> prof;
    for (int j = 0; j <= 80; ++j)
        prof.emplace_back(8., 0.5 * double(j));
    const indexed_triangle_set cyl = r7_revolve(prof, 128);
    r7_require_closed(cyl);
    const PaintSplitRegion r = paint_split_region(cyl, r7_mask_where(cyl, [](int, const Vec3d& g) { return g.z() > 20.; }));
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() == 1);
    const double limb  = R7_PI * 64. * 20.;
    const double taper = 20.;
    const double tn    = r7_tan(taper); // 0.40 (21.6 degrees)
    double z1[3], z3[3], z_axis[3], vol[3]; // straight, In, Out
    for (int k = 0; k < 3; ++k) {
        PaintSplitSkinParams p = r7_shell(2., k == 0 ? 0. : taper);
        p.taper_out            = k == 2;
        p.key_depth            = 6.;
        CAPTURE(k);
        const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(cyl, r, { 0 }, p);
        REQUIRE(m.ok());
        REQUIRE(m.pieces.size() == 1);
        r7_require_closed(m.pieces[0]);
        r7_require_closed(m.body);
        CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-5));
        CHECK(m.claims[0].shell_cores_filled == 1);
        CHECK(m.claims[0].shell_caps == 1);
        // The band closes on its own: the core joins by the real walls, no fallback to the cone.
        CHECK(m.claims[0].shell_key_loops == 1);
        CHECK(m.claims[0].shell_real_joins == 1);
        CHECK_FALSE(m.claims[0].shell_key_fallback);
        if (const char* dump = std::getenv("PAINT_SPLIT_DUMP"); dump != nullptr && *dump != 0)
            r7_dump_obj(std::string(dump) + "/keycyl_" + (k == 0 ? "t0" : k == 1 ? "in" : "out") + "_piece.obj", m.pieces[0]);
        vol[k]    = m.piece_volume[0];
        z1[k]     = r7_lowest(m.pieces[0], 7., 0.01);
        z3[k]     = r7_lowest(m.pieces[0], 5., 0.01);
        z_axis[k] = r7_lowest(m.pieces[0], 0.01, 0.01);
    }
    CAPTURE(tn, z1[0], z1[1], z1[2], z3[0], z3[1], z3[2], z_axis[0], z_axis[1], z_axis[2], vol[0], vol[1], vol[2], limb);
    // Straight: a flat end at the paint line, the whole limb.
    CHECK(std::abs(z1[0] - 20.) < 0.15);
    CHECK(std::abs(z_axis[0] - 20.) < 0.15);
    CHECK_THAT(vol[0], WithinRel(limb, 0.02));
    // The wall near the seam: In rises into the piece, Out drops into the body, tan x the distance in from the skin.
    CHECK(z1[1] - z1[0] > 0.6 * tn);
    CHECK(z1[2] - z1[0] < -0.6 * tn);
    CHECK(z3[1] - z3[0] > 0.7 * 3. * tn);
    CHECK(z3[2] - z3[0] < -0.7 * 3. * tn);
    CHECK(z3[1] - z3[0] < 1.3 * 3. * tn);
    CHECK(z3[2] - z3[0] > -1.3 * 3. * tn);
    // The flat top at Key depth: 6 x tan above (In) or below (Out) the paint line on the axis.
    CHECK(std::abs(z_axis[1] - 20. - 6. * tn) < 0.4);
    CHECK(std::abs(z_axis[2] - 20. + 6. * tn) < 0.4);
    // The frustum's volume: the band's wedge (a cone ring 6 deep) off or onto the limb.
    const double wedge = R7_PI * tn * (64. * 6. - 8. * 36. + 2. * 6. * 6. * 6. / 6.); // ring of radii 2..8, offset tan x (8 - r)
    CHECK(vol[1] < vol[0] - 0.7 * wedge);
    CHECK(vol[1] > vol[0] - 1.3 * wedge);
    CHECK(vol[2] > vol[0] + 0.7 * wedge);
    CHECK(vol[2] < vol[0] + 1.3 * wedge);
}

// Option C (design section 15): the membrane cap on the R7h limb. The cap is a membrane (no R7h cap kept), the cut is
// closed and conserves volume, the flat top sits at Key depth x tan on the axis, Full's apex at the radius x tan, and the
// piece is the analytic frustum within 3 % of the wedge, In and Out.
TEST_CASE("Paint split membrane cap: a painted limb's end is the membrane, its top and wedge as designed", "[PaintSplit][PaintSplitR7][PaintSplitMembrane]")
{
    std::vector<std::pair<double, double>> prof;
    for (int j = 0; j <= 80; ++j)
        prof.emplace_back(8., 0.5 * double(j));
    const indexed_triangle_set cyl = r7_revolve(prof, 128);
    const PaintSplitRegion     r   = paint_split_region(cyl, r7_mask_where(cyl, [](int, const Vec3d& g) { return g.z() > 20.; }));
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() == 1);
    const double limb = R7_PI * 64. * 20.;
    const double tn   = r7_tan(20.);
    // In and Out at Key 6 (the flat top), In at Key 0 (Full: the apex on the axis, 8 x tan).
    for (int k = 0; k < 3; ++k) {
        PaintSplitSkinParams p = r7_shell(2., 20.);
        p.taper_out            = k == 1;
        p.key_depth            = k == 2 ? 0. : 6.;
        p.membrane.on          = true;
        CAPTURE(k);
        const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(cyl, r, { 0 }, p);
        REQUIRE(m.ok());
        REQUIRE(m.pieces.size() == 1);
        r7_require_closed(m.pieces[0]);
        r7_require_closed(m.body);
        CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-5));
        CHECK(m.claims[0].membrane_caps == 1);
        CHECK(m.claims[0].membrane_refused == 0);
        CHECK_FALSE(m.claims[0].shell_key_fallback);
        const double s      = p.taper_out ? -1. : 1.;
        const double K      = k == 2 ? 8. : 6.;
        const double z_axis = r7_lowest(m.pieces[0], 0.01, 0.01);
        const double wedge  = R7_PI * tn * (64. * K - 8. * K * K + K * K * K / 3.);
        CAPTURE(z_axis, m.piece_volume[0], limb, wedge);
        CHECK(std::abs(z_axis - (20. + s * K * tn)) < 0.05);
        CHECK(std::abs(m.piece_volume[0] - (limb - s * wedge)) < 0.03 * wedge);
    }
}

// Option C: the untangle drops the feet's small zigzag loops and measures how far the dropped points were from the kept
// rim; a fold bigger than MembraneCap::untangle_max (6 mm) measures over it, so the membrane refuses that plane.
TEST_CASE("Paint split membrane cap: the untangle drops a zigzag and measures a fold over its bound", "[PaintSplit][PaintSplitMembrane]")
{
    // A circle of radius 20 (400 points, 0.31 mm apart) with a figure-eight lobe tied into it: the lobe's run goes out
    // `size` mm, crosses itself and comes back, so the projected loop crosses itself once.
    auto loop_with_lobe = [](double size) {
        std::vector<Vec3d> pts;
        const int          n = 400, at = 100, lobe = 24;
        for (int i = 0; i < n; ++i) {
            const double a = 2. * R7_PI * double(i) / double(n);
            const Vec3d  c(20. * std::cos(a), 20. * std::sin(a), 0.);
            pts.push_back(c);
            if (i == at) {
                // Out along the radius and back, swapping sides half way: a twisted lobe (one self-crossing).
                const Vec3d rad = c.normalized(), tan(-std::sin(a), std::cos(a), 0.);
                for (int q = 1; q <= lobe; ++q) {
                    const double t = double(q) / double(lobe + 1);
                    const double o = size * std::sin(R7_PI * t);
                    const double w = 0.8 * std::cos(R7_PI * t);
                    pts.push_back(c + o * rad + w * tan);
                }
            }
        }
        return pts;
    };
    auto crossings = [](const std::vector<Vec3d>& p, const std::vector<size_t>& keep) {
        auto cr = [](const Vec3d& o, const Vec3d& a, const Vec3d& b) { return (a.x() - o.x()) * (b.y() - o.y()) - (a.y() - o.y()) * (b.x() - o.x()); };
        const size_t m = keep.size();
        size_t       x = 0;
        for (size_t i = 0; i < m; ++i)
            for (size_t j = i + 2; j < m; ++j) {
                if (i == 0 && j + 1 == m)
                    continue;
                const Vec3d &a = p[keep[i]], &b = p[keep[(i + 1) % m]], &c = p[keep[j]], &d = p[keep[(j + 1) % m]];
                if (cr(a, b, c) * cr(a, b, d) < 0. && cr(c, d, a) * cr(c, d, b) < 0.)
                    ++x;
            }
        return x;
    };
    const double bound = PaintSplitSkinParams().membrane.untangle_max;
    CHECK(bound == 6.);
    for (const double size : { 1.5, 9. }) {
        CAPTURE(size);
        const std::vector<Vec3d> pts = loop_with_lobe(size);
        std::vector<size_t>      all(pts.size());
        for (size_t i = 0; i < all.size(); ++i)
            all[i] = i;
        REQUIRE(crossings(pts, all) > 0);
        double                    dev  = -1.;
        const std::vector<size_t> keep = paint_split_untangle_loop(pts, Vec3d::UnitZ(), &dev);
        CAPTURE(dev, keep.size(), pts.size());
        CHECK(crossings(pts, keep) == 0);
        CHECK(keep.size() >= 400 - 2);
        CHECK(keep.size() < pts.size());
        if (size < bound)
            CHECK(dev < bound);
        else
            CHECK(dev > bound);
        CHECK(std::abs(dev - size) < 0.6);
    }
    // A simple loop is left as it is.
    const std::vector<Vec3d> circle = [] {
        std::vector<Vec3d> c;
        for (int i = 0; i < 200; ++i)
            c.emplace_back(10. * std::cos(2. * R7_PI * i / 200.), 10. * std::sin(2. * R7_PI * i / 200.), 0.);
        return c;
    }();
    double dev0 = -1.;
    CHECK(paint_split_untangle_loop(circle, Vec3d::UnitZ(), &dev0).size() == circle.size());
    CHECK(dev0 == 0.);
}

// Option C: the one-side test. A short limb (its end 4 mm past the paint line) puts the selected end face over the cap,
// so the test sees skin: the cap is used (all of it on the piece's side). With the threshold below 0 the same cap is
// refused and the loop keeps R7h's cap, still a closed cut.
TEST_CASE("Paint split membrane cap: the one-side test sees a short limb's end and its refusal keeps R7h's cap", "[PaintSplit][PaintSplitMembrane]")
{
    std::vector<std::pair<double, double>> prof;
    for (int j = 0; j <= 48; ++j)
        prof.emplace_back(8., 0.5 * double(j));
    const indexed_triangle_set stub = r7_revolve(prof, 128);
    const PaintSplitRegion     r    = paint_split_region(stub, r7_mask_where(stub, [](int, const Vec3d& g) { return g.z() > 20.; }));
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() == 1);
    PaintSplitSkinParams p = r7_shell(2., 20.);
    p.key_depth            = 6.;
    p.membrane.on                  = true;
    const PaintSplitMultiPieces on = paint_split_assign_nearest_multi(stub, r, { 0 }, p);
    REQUIRE(on.ok());
    CAPTURE(on.claims[0].membrane_log);
    CHECK(on.claims[0].membrane_caps == 1);
    CHECK(on.claims[0].membrane_log.find(" 0.000 % of 0.000 mm2") == std::string::npos); // the test saw skin
    p.membrane.one_side_max            = -1.;
    const PaintSplitMultiPieces refused = paint_split_assign_nearest_multi(stub, r, { 0 }, p);
    REQUIRE(refused.ok());
    CAPTURE(refused.claims[0].membrane_log);
    CHECK(refused.claims[0].membrane_caps == 0);
    CHECK(refused.claims[0].membrane_refused == 1);
    CHECK(refused.claims[0].membrane_log.find("selection on both sides") != std::string::npos);
    r7_require_closed(refused.pieces[0]);
    r7_require_closed(refused.body);
    CHECK_THAT(refused.piece_volume[0] + refused.body_volume + refused.loose_volume, WithinRel(refused.source_volume, 1e-5));
}

// R7e probe (hidden): the owner's figure at his hand-test settings, through the gizmo's path (every OK component of the
// picked patch, each claim with the earlier ones excluded, Show cut exactly). PAINT_SPLIT_GRINCH=<3mf>,
// PAINT_SPLIT_SHELL_PICK=<patch numbers>, PAINT_SPLIT_PROBE_MODES=s<depth>_<taper>[o][c],..., PAINT_SPLIT_DUMP=<dir>.
// Per mode: the piece's skin against the selection (coverage, leak onto the rest's skin), its cut faces by depth under the
// selection and by distance from the paint line, and the loops' shape.
TEST_CASE("Paint split R7e: probe the owner's figure at his settings", "[.][PaintSplitR7eProbe]")
{
    const char* path = std::getenv("PAINT_SPLIT_GRINCH");
    const char* dump = std::getenv("PAINT_SPLIT_DUMP");
    if (path == nullptr || *path == 0) {
        WARN("PAINT_SPLIT_GRINCH not set");
        return;
    }
    auto list_of = [](const char* env, const std::string& dflt) {
        std::vector<std::string> out;
        std::string              s = env != nullptr ? std::string(env) : dflt, cur;
        for (char ch : s + ",")
            if (ch == ',') {
                if (!cur.empty())
                    out.push_back(cur);
                cur.clear();
            } else
                cur += ch;
        return out;
    };
    const std::vector<std::string> picks = list_of(std::getenv("PAINT_SPLIT_SHELL_PICK"), "7");
    const std::vector<std::string> modes = list_of(std::getenv("PAINT_SPLIT_PROBE_MODES"), "s0.2_0,s0.2_0o,s0.2_35,s0.2_35o");
    DynamicPrintConfig        config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::Enable };
    Model                     model = Model::read_from_file(path, &config, &ctxt, LoadStrategy::LoadModel | LoadStrategy::Silence);
    const ModelVolume*        mv    = nullptr;
    const ModelObject*        mo    = nullptr;
    for (const ModelObject* o : model.objects)
        for (const ModelVolume* v : o->volumes)
            if (v->is_model_part() && !v->mmu_segmentation_facets.empty() && (mv == nullptr || v->mesh().its.indices.size() > mv->mesh().its.indices.size()))
                mv = v, mo = o;
    REQUIRE(mv != nullptr);
    TriangleMesh tm = mv->mesh();
    tm.transform(mo->instances.front()->get_transformation().get_matrix_no_offset() * mv->get_matrix(), true);
    const TriangleSelector::TriangleSplittingData paint = mv->mmu_segmentation_facets.get_data();
    const PaintSplitPart                          part  = paint_split_prepare_part(tm.its);
    REQUIRE(part.ok);
    TriangleSelector sel(tm);
    sel.deserialize(paint, true);
    std::vector<char> covered(tm.its.indices.size(), 0);
    int               n = 0;
    for (size_t s = 1; s < paint.used_states.size(); ++s) {
        if (!paint.used_states[s])
            continue;
        std::vector<int>           src;
        const indexed_triangle_set leaves = sel.get_facets_strict(EnforcerBlockerType(s), &src);
        for (size_t i = 0; i < leaves.indices.size(); ++i) {
            if (src[i] < 0 || covered[size_t(src[i])])
                continue;
            const Vec3i32& t    = leaves.indices[i];
            const Vec3f    hit  = (leaves.vertices[t[0]] + leaves.vertices[t[1]] + leaves.vertices[t[2]]) / 3.f;
            const auto     mask = paint_split_pick(tm, paint, TriangleSelector::TriangleSplittingData(), src[i], hit, false);
            {
                TriangleSelector m(tm);
                m.deserialize(mask, true);
                std::vector<int> msrc;
                m.get_facets_strict(EnforcerBlockerType::ENFORCER, &msrc);
                for (int f : msrc)
                    if (f >= 0)
                        covered[size_t(f)] = 1;
            }
            const PaintSplitRegion r = paint_split_region(tm.its, mask);
            if (r.error != PaintSplitError::None || r.num_components() == 0)
                continue;
            double amax = 0.;
            for (double a : r.area)
                amax = std::max(amax, a);
            if (amax < 100.)
                continue;
            ++n;
            if (std::find(picks.begin(), picks.end(), std::to_string(n)) == picks.end())
                continue;
            const std::vector<int> comps = paint_split_pass_components(r);
            WARN("patch " << n << ": " << r.num_components() << " component(s), " << comps.size() << " OK");
            for (int c : comps) {
                std::ostringstream ls;
                for (const PaintSplitLoop& loop : r.loops[size_t(c)]) {
                    // Plane fit: the smallest eigenvalue's direction; residual = max distance from that plane.
                    Vec3d cen = Vec3d::Zero();
                    for (const DrawCutSample& q : loop.pts)
                        cen += q.pos;
                    cen /= double(std::max<size_t>(1, loop.pts.size()));
                    Eigen::Matrix3d cov = Eigen::Matrix3d::Zero();
                    for (const DrawCutSample& q : loop.pts)
                        cov += (q.pos - cen) * (q.pos - cen).transpose();
                    Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> es(cov);
                    const Vec3d nrm = es.eigenvectors().col(0);
                    double      res = 0., rad = 0.;
                    for (const DrawCutSample& q : loop.pts)
                        res = std::max(res, std::abs((q.pos - cen).dot(nrm))), rad += (q.pos - cen).norm();
                    rad /= double(std::max<size_t>(1, loop.pts.size()));
                    // Zigzag: the mean distance of a sample from the chord of its neighbours 3 samples away.
                    double zig = 0.;
                    const size_t np = loop.pts.size();
                    for (size_t k = 0; k < np && np > 6; ++k) {
                        const Vec3d a = loop.pts[(k + np - 3) % np].pos, b = loop.pts[(k + 3) % np].pos, p = loop.pts[k].pos;
                        const Vec3d ab = b - a;
                        const double l2 = ab.squaredNorm();
                        const double tt = l2 > 0. ? std::clamp((p - a).dot(ab) / l2, 0., 1.) : 0.;
                        zig += (p - (a + tt * ab)).norm();
                    }
                    zig /= double(std::max<size_t>(1, np));
                    ls << " [" << np << " pts, " << loop.length << " mm, centre " << cen.transpose() << ", plane n " << nrm.transpose()
                       << ", off-plane " << res << " mm, mean radius " << rad << " mm, zigzag " << zig << " mm]";
                }
                WARN("  component " << c << ": area " << r.area[size_t(c)] << " mm2, " << r.loops[size_t(c)].size() << " loop(s):" << ls.str());
            }
            // The selection and the rest, for the skin test.
            indexed_triangle_set S, U;
            S.vertices = U.vertices = r.surface.vertices;
            double area_s = 0.;
            for (size_t f = 0; f < r.surface.indices.size(); ++f) {
                const bool sel_f = r.facet_comp[f] >= 0 && std::find(comps.begin(), comps.end(), r.facet_comp[f]) != comps.end();
                (sel_f ? S : U).indices.push_back(r.surface.indices[f]);
                if (sel_f) {
                    const Vec3f* v = &r.surface.vertices[0];
                    const auto&  t = r.surface.indices[f];
                    area_s += 0.5 * double((v[t[1]] - v[t[0]]).cross(v[t[2]] - v[t[0]]).norm());
                }
            }
            const AABBMesh ts(S), tu(U);
            // The paint line, sampled every 0.1 mm into a 1 mm grid.
            std::unordered_map<int64_t, std::vector<Vec3d>> grid;
            auto gkey = [](int i, int j, int k) { return (int64_t(i + 100000) * 200003 + int64_t(j + 100000)) * 200003 + int64_t(k + 100000); };
            for (int c : comps)
                for (const PaintSplitLoop& loop : r.loops[size_t(c)])
                    for (size_t k = 0; k < loop.pts.size(); ++k) {
                        const Vec3d a = loop.pts[k].pos, b = loop.pts[(k + 1) % loop.pts.size()].pos;
                        const int   ns = std::max(1, int(std::ceil((b - a).norm() / 0.1)));
                        for (int j = 0; j < ns; ++j) {
                            const Vec3d p = a + (b - a) * (double(j) / ns);
                            grid[gkey(int(std::floor(p.x())), int(std::floor(p.y())), int(std::floor(p.z())))].push_back(p);
                        }
                    }
            auto loop_dist = [&](const Vec3d& p) {
                double     best = 1e9;
                const int  i0 = int(std::floor(p.x())), j0 = int(std::floor(p.y())), k0 = int(std::floor(p.z()));
                for (int di = -4; di <= 4; ++di)
                    for (int dj = -4; dj <= 4; ++dj)
                        for (int dk = -4; dk <= 4; ++dk) {
                            auto it = grid.find(gkey(i0 + di, j0 + dj, k0 + dk));
                            if (it != grid.end())
                                for (const Vec3d& q : it->second)
                                    best = std::min(best, (q - p).norm());
                        }
                return best;
            };
            auto tri_area = [](const indexed_triangle_set& its, size_t f) {
                const auto& t = its.indices[f];
                return 0.5 * double((its.vertices[t[1]] - its.vertices[t[0]]).cross(its.vertices[t[2]] - its.vertices[t[0]]).norm());
            };
            auto tri_c = [](const indexed_triangle_set& its, size_t f) {
                const auto& t = its.indices[f];
                return ((its.vertices[t[0]] + its.vertices[t[1]] + its.vertices[t[2]]) / 3.f).cast<double>();
            };
            for (const std::string& mode : modes) {
                PaintSplitSkinParams p;
                bool                 coarse = false;
                if (!r7_parse_shell_mode(mode, p, coarse))
                    continue;
                const PaintSplitSkinParams pc = coarse ? paint_split_coarse_params(p) : p;
                const auto                 t0 = std::chrono::steady_clock::now();
                std::vector<double>        secs;
                const std::vector<std::shared_ptr<const PaintSplitClaim>> claims = paint_split_builtin_claims(part, r, comps, pc, &secs);
                const double claim_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                std::vector<const PaintSplitClaim*> raw;
                for (const auto& c : claims)
                    raw.push_back(c.get());
                const auto t1 = std::chrono::steady_clock::now();
                const std::vector<indexed_triangle_set> cs = paint_split_claim_cut_surfaces(part.mesh, raw, nullptr, p.style == PaintSplitStyle::Shell);
                const double cut_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t1).count();
                const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(part.mesh, r, comps, pc, claims);
                if (!m.ok()) {
                    WARN("  " << mode << ": FAILED (" << paint_split_error_message(m.error) << ")");
                    continue;
                }
                std::ostringstream os;
                os << "  " << mode << ": claims " << claim_s << " s, Show cut booleans " << cut_s << " s";
                for (size_t k = 0; k < claims.size(); ++k)
                    os << "; claim " << k << " cores " << claims[k]->stats.shell_cores << " filled " << claims[k]->stats.shell_cores_filled
                       << " caps " << claims[k]->stats.shell_caps << " voxel " << claims[k]->stats.voxel << " key loops "
                       << claims[k]->stats.shell_key_loops << " real joins " << claims[k]->stats.shell_real_joins << " fill joins "
                       << claims[k]->stats.shell_fill_joins << (claims[k]->stats.shell_key_fallback ? " KEY FALLBACK" : "");
                // The pieces' skin and cut faces.
                double on_s = 0., on_u = 0., cut_near = 0., cut_floor = 0., cut_shallow = 0., cut_deep = 0., cut_area = 0.;
                size_t n_shells = 0;
                const double depth = p.depth, near_r = 2. * depth + 1.5;
                for (size_t k = 0; k < m.pieces.size(); ++k) {
                    const indexed_triangle_set& pc_mesh = m.pieces[k];
                    n_shells += its_split(pc_mesh).size();
                    for (size_t f = 0; f < pc_mesh.indices.size(); ++f) {
                        const double a = tri_area(pc_mesh, f);
                        const Vec3d  g = tri_c(pc_mesh, f);
                        if (k < m.pieces_from_source.size() && f < m.pieces_from_source[k].size() && m.pieces_from_source[k][f]) {
                            (ts.squared_distance(g) <= tu.squared_distance(g) ? on_s : on_u) += a;
                            continue;
                        }
                        cut_area += a;
                        const double ds = std::sqrt(ts.squared_distance(g));
                        if (loop_dist(g) <= near_r)
                            cut_near += a;
                        else if (ds < 0.5 * depth)
                            cut_shallow += a;
                        else if (ds <= 1.5 * depth + 0.3)
                            cut_floor += a;
                        else
                            cut_deep += a;
                    }
                }
                double sx_area = 0., sx_small = 0.;
                size_t sx_comps = 0;
                for (const indexed_triangle_set& c : cs) {
                    const R7CutStats st = r7_cut_stats(c);
                    sx_area += st.area, sx_small += st.small_area, sx_comps += st.comps;
                }
                os << "\n    piece skin on the selection " << on_s << " mm2 of " << area_s << " (" << 100. * on_s / area_s << " %), on the rest "
                   << on_u << " mm2; " << n_shells << " shell(s), volume " << m.piece_volume[0] << " mm3, loose " << m.loose_volume
                   << "\n    piece cut faces " << cut_area << " mm2: near the paint line (" << near_r << " mm) " << cut_near
                   << ", shallow (< depth/2) " << cut_shallow << ", floor " << cut_floor << ", deep " << cut_deep
                   << "\n    Show cut surface " << sx_area << " mm2 in " << sx_comps << " piece(s), small " << sx_small << " mm2";
                WARN(os.str());
                if (dump != nullptr && *dump != 0) {
                    const std::string base = std::string(dump) + "/p" + std::to_string(n) + "_" + mode;
                    for (size_t k = 0; k < cs.size(); ++k)
                        r7_dump_obj(base + "_cut" + std::to_string(k) + ".obj", cs[k]);
                    for (size_t k = 0; k < m.pieces.size(); ++k)
                        r7_dump_obj(base + "_piece" + std::to_string(k) + ".obj", m.pieces[k]);
                    // The rest near the pieces, for sections.
                    BoundingBoxf3 pb;
                    for (const indexed_triangle_set& pm : m.pieces)
                        for (const Vec3f& v : pm.vertices)
                            pb.merge(v.cast<double>());
                    pb.min -= Vec3d::Constant(8.), pb.max += Vec3d::Constant(8.);
                    indexed_triangle_set bc;
                    std::vector<int>     remap(m.body.vertices.size(), -1);
                    for (const Vec3i32& t : m.body.indices) {
                        bool in = false;
                        for (int k = 0; k < 3; ++k)
                            in |= pb.contains(m.body.vertices[t[k]].cast<double>());
                        if (!in)
                            continue;
                        Vec3i32 nt;
                        for (int k = 0; k < 3; ++k) {
                            int& rr = remap[size_t(t[k])];
                            if (rr < 0)
                                rr = int(bc.vertices.size()), bc.vertices.push_back(m.body.vertices[t[k]]);
                            nt[k] = rr;
                        }
                        bc.indices.push_back(nt);
                    }
                    r7_dump_obj(base + "_body.obj", bc);
                }
            }
            if (dump != nullptr && *dump != 0)
                r7_dump_obj(std::string(dump) + "/p" + std::to_string(n) + "_paint.obj", S);
        }
    }
}
