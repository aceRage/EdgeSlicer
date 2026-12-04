// Paint Split R7 (tests/design_paint_split.md section 9): the Projected style, and the cut-wall smoothness metrics
// section 9 measures every style with (also the hidden harness over the owner's models, [PaintSplitSmoothness]).
#include <catch2/catch.hpp>

#include <libslic3r/AABBMesh.hpp>
#include <libslic3r/DrawCut.hpp>
#include <libslic3r/Model.hpp>
#include <libslic3r/PaintSplit.hpp>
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

// R7c: the Shell style (2 mm, taper 10 %, the default core rule).
PaintSplitSkinParams r7_shell(double depth = 2., double taper = 10., double enclose = 0.55)
{
    PaintSplitSkinParams p;
    p.style         = PaintSplitStyle::Shell;
    p.depth         = depth;
    p.taper_pct     = taper;
    p.shell_enclose = enclose;
    return p;
}

PaintSplitSkinParams r7_projected(double depth = 2., double smooth = 1.0, double draft = 0.)
{
    PaintSplitSkinParams p;
    p.style          = PaintSplitStyle::Projected;
    p.proj_depth     = depth;
    p.proj_smooth    = smooth;
    p.proj_draft_deg = draft;
    return p;
}

} // namespace

// ------------------------------------------------------------------------------------------------ R7 Projected

TEST_CASE("Paint split R7: the projected badge is a straight-walled closed piece with a flat floor", "[PaintSplit][PaintSplitR7]")
{
    const R7Badge         b    = r7_badge();
    const PaintSplitPart  part = paint_split_prepare_part(b.mesh);
    REQUIRE(part.ok);
    const PaintSplitClaim claim = paint_split_nearest_cutter(part, b.region, 0, r7_projected());
    REQUIRE(claim.error == PaintSplitError::None);
    REQUIRE(!claim.mesh.indices.empty());
    r7_require_closed(claim.mesh);
    CHECK(its_volume(claim.mesh) > 0.);
    // The direction is against the region's mean normal: into the sphere along -axis.
    CHECK(claim.stats.proj_dir.dot(-b.axis) > 0.999);
    CHECK(claim.key != 0);

    const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(b.mesh, b.region, { 0 }, r7_projected());
    REQUIRE(m.ok());
    REQUIRE(m.pieces.size() == 1);
    r7_require_closed(m.pieces[0]);
    r7_require_closed(m.body);
    CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-6));
    CHECK(claim.stats.proj_patches == 1);
    CHECK_FALSE(claim.stats.proj_fallback);
    // R7b: the piece reaches 2 mm behind its own skin along the direction, at every point (not 2 mm behind the
    // deepest painted point, which on this cap would be 8 mm behind its centre).
    const Vec3d dir = claim.stats.proj_dir;
    auto behind = [&dir](const Vec3f& pf) {
        const Vec3d  p = pf.cast<double>();
        const Vec3d  q = p - p.dot(dir) * dir;
        const double r = std::sqrt(std::max(0., 15. * 15. - q.squaredNorm()));
        return p.dot(dir) + r; // the skin's first hit along dir is at -r
    };
    double deepest = 0.;
    for (const Vec3f& p : m.pieces[0].vertices)
        deepest = std::max(deepest, behind(p));
    CHECK(deepest < 2.15);
    CHECK(deepest > 1.85);

    // The walls run along the direction (draft 0); the rest of the cut is the floor, 2 mm behind the skin.
    const indexed_triangle_set walls = r7_walls(b.mesh, claim);
    REQUIRE(!walls.indices.empty());
    size_t wall = 0, floor = 0, off = 0, at_two = 0;
    for (size_t f = 0; f < walls.indices.size(); ++f) {
        const Vec3i32& t = walls.indices[f];
        const Vec3d    c = (walls.vertices[t[1]] - walls.vertices[t[0]]).cast<double>().cross((walls.vertices[t[2]] - walls.vertices[t[0]]).cast<double>());
        if (0.5 * c.norm() < 1e-4)
            continue; // a sliver's normal says nothing
        if (std::abs(c.normalized().dot(dir)) < 1e-2) {
            ++wall;
            continue;
        }
        ++floor;
        for (int k = 0; k < 3; ++k) {
            const double d = behind(walls.vertices[t[k]]);
            off += d > 2.15;
            at_two += std::abs(d - 2.) < 0.15;
        }
    }
    // (Just outside the painted rim, where the smoothed outline overhangs the staircase, the floor carries the rim's
    // depth while the sphere drops away: shallower there, never deeper.)
    CAPTURE(wall, floor, off, at_two);
    CHECK(wall > 0);
    CHECK(floor > 0);
    CHECK(off == 0);
    CHECK(at_two > 3 * floor * 8 / 10);
}

TEST_CASE("Paint split R7: smoothness of the projected wall against the nearest skin (regression thresholds)", "[PaintSplit][PaintSplitR7]")
{
    const R7Badge        b    = r7_badge();
    const PaintSplitPart part = paint_split_prepare_part(b.mesh);
    REQUIRE(part.ok);
    const PaintSplitClaim nsk = paint_split_nearest_cutter(part, b.region, 0, PaintSplitSkinParams());
    const PaintSplitClaim proj = paint_split_nearest_cutter(part, b.region, 0, r7_projected());
    const PaintSplitClaim raw  = paint_split_nearest_cutter(part, b.region, 0, r7_projected(2., 0.));
    REQUIRE(!nsk.mesh.indices.empty());
    REQUIRE(!proj.mesh.indices.empty());
    REQUIRE(!raw.mesh.indices.empty());
    const std::vector<Vec3d> v  = proj.stats.proj_dirs, vr = raw.stats.proj_dirs;
    const R7Wall             wn = r7_wall(r7_walls(b.mesh, nsk));
    const R7Wall             wp = r7_wall(r7_walls(b.mesh, proj), &v);
    const R7Wall             wr = r7_wall(r7_walls(b.mesh, raw), &vr);
    WARN("nearest skin: " << wn);
    WARN("projected, smooth 1 mm: " << wp);
    WARN("projected, raw outline: " << wr);
    // The paint line is a circle of radius 12 on the sphere (57.3 / 12 = 4.8 deg/mm when perfectly smooth); its seam
    // where the smoothed prism meets the sphere stays close to that, the nearest skin's follows the facets' staircase.
    CHECK(wp.seam_turn > 0.);
    // (The seam also turns where it crosses the sphere's own facets: about 23 deg/mm on this 96-segment sphere.)
    CHECK(wp.seam_turn < 30.);
    // The wall itself: a ruled surface along the direction over a smoothed curve.
    CHECK(wp.dih_mean < 3.);
    CHECK(wp.gt30 < 0.005);
    CHECK(wp.dev_p95 < 0.05);
    CHECK(wp.dev_p95 < 0.5 * wn.dev_p95);
    CHECK(wp.dih_mean < 0.5 * wn.dih_mean);
    // Smoothing the outline is what removes the staircase from the projected wall.
    CHECK(wp.seam_turn < 0.6 * wr.seam_turn);
    CHECK(wp.dih_mean < wr.dih_mean);
}

TEST_CASE("Paint split R7: draft tilts the walls so the piece pulls out; through cuts the whole part", "[PaintSplit][PaintSplitR7]")
{
    const R7Badge        b    = r7_badge();
    const PaintSplitPart part = paint_split_prepare_part(b.mesh);
    REQUIRE(part.ok);
    SECTION("draft 10 degrees")
    {
        const PaintSplitClaim claim = paint_split_nearest_cutter(part, b.region, 0, r7_projected(2., 1.0, 10.));
        REQUIRE(!claim.mesh.indices.empty());
        r7_require_closed(claim.mesh);
        CHECK_FALSE(claim.stats.proj_draft_clamped);
        CHECK_THAT(claim.stats.proj_draft_used, WithinAbs(10., 1e-9));
        // The prism runs straight in front of the paint and narrows towards its floor (+v) from where the outline meets
        // the skin: no wall's outward normal leans against v (nothing of the socket overhangs the piece as it comes out
        // along -v), and the drafted walls lean by the draft.
        const Vec3d  v     = claim.stats.proj_dir;
        const double sin_d = std::sin(10. * R7_PI / 180.);
        size_t       walls = 0, drafted = 0, under = 0;
        for (size_t f = 0; f < claim.mesh.indices.size(); ++f) {
            const Vec3i32& t = claim.mesh.indices[f];
            const Vec3d    c = (claim.mesh.vertices[t[1]] - claim.mesh.vertices[t[0]]).cast<double>().cross((claim.mesh.vertices[t[2]] - claim.mesh.vertices[t[0]]).cast<double>());
            if (c.norm() < 1e-6)
                continue;
            const double d = c.normalized().dot(v);
            if (std::abs(d) > 0.99 || d > 0.5)
                continue; // the caps, and the floor behind the skin (R7b), which faces +v
            ++walls;
            drafted += std::abs(d - sin_d) < 0.02;
            under += d < -1e-3;
        }
        CAPTURE(walls, drafted, under);
        CHECK(walls > 0);
        CHECK(drafted > walls / 4);
        CHECK(under == 0);
        const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(b.mesh, b.region, { 0 }, r7_projected(2., 1.0, 10.));
        REQUIRE(m.ok());
        r7_require_closed(m.pieces[0]);
        CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-6));
    }
    SECTION("through")
    {
        const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(b.mesh, b.region, { 0 }, r7_projected(0.));
        REQUIRE(m.ok());
        r7_require_closed(m.pieces[0]);
        // A cylinder of the silhouette's radius (12 mm) through the whole sphere: most of it.
        const double cyl = 4. / 3. * R7_PI * 15. * 15. * 15. - 4. / 3. * R7_PI * std::pow(15. * 15. - 12. * 12., 1.5);
        CHECK_THAT(m.piece_volume[0], WithinRel(cyl, 0.06));
        CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-6));
    }
}

TEST_CASE("Paint split R7: an axis is pushed into the part, a band is cut as patches, another shell is never cut", "[PaintSplit][PaintSplitR7]")
{
    const R7Badge        b    = r7_badge();
    const PaintSplitPart part = paint_split_prepare_part(b.mesh);
    REQUIRE(part.ok);
    SECTION("an axis given either way round runs into the part")
    {
        PaintSplitSkinParams p = r7_projected();
        p.proj_dir             = Vec3d::UnitZ();
        const PaintSplitClaim a = paint_split_nearest_cutter(part, b.region, 0, p);
        p.proj_dir              = -Vec3d::UnitZ();
        const PaintSplitClaim c = paint_split_nearest_cutter(part, b.region, 0, p);
        REQUIRE(!a.mesh.indices.empty());
        CHECK(a.stats.proj_dir.isApprox(-Vec3d::UnitZ()));
        CHECK(c.stats.proj_dir.isApprox(-Vec3d::UnitZ()));
    }
    SECTION("a band round a sphere faces every way: it is cut as patches, each along its own direction, 2 mm deep")
    {
        const indexed_triangle_set sph = its_make_sphere(15., 2. * R7_PI / 64.); // an equator band on a sphere
        const PaintSplitRegion     r   = paint_split_region(sph, r7_mask_where(sph, [&](int, const Vec3d& g) { return std::abs(g.z()) < 4.; }));
        REQUIRE(r.error == PaintSplitError::None);
        const PaintSplitClaim c = paint_split_nearest_cutter(sph, r, 0, r7_projected());
        CHECK(c.error == PaintSplitError::None);
        REQUIRE(!c.mesh.indices.empty());
        CHECK_FALSE(c.stats.proj_fallback);
        CHECK(c.stats.proj_patches >= 3);
        CHECK(c.stats.proj_patches == c.stats.proj_patches_own);
        CHECK(c.stats.proj_outline > 0);
        r7_require_closed(c.mesh);
        const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(sph, r, { 0 }, r7_projected());
        REQUIRE(m.ok());
        r7_require_closed(m.pieces[0]);
        r7_require_closed(m.body);
        CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-6));
        // A shell about 2 mm thick under 754 mm2 of band: never deeper than the floor behind the skin.
        double rmin = 15.;
        for (const Vec3f& v : m.pieces[0].vertices)
            rmin = std::min(rmin, double(v.norm()));
        CHECK(rmin > 12.7);
        CHECK(m.piece_volume[0] > 600.);
    }
    SECTION("a separate shell where the prism starts is left whole")
    {
        // A small sphere floating just in front of the badge, on the axis: the prism's first millimetre passes through it.
        indexed_triangle_set mesh = b.mesh;
        indexed_triangle_set blob = its_make_sphere(1.5, 2. * R7_PI / 32.);
        for (Vec3f& p : blob.vertices)
            p += (b.axis * 17.).cast<float>();
        its_merge(mesh, blob);
        const Vec3d            ax = b.axis;
        const PaintSplitRegion r  = paint_split_region(mesh, r7_mask_where(mesh, [ax](int, const Vec3d& g) {
            return g.dot(ax) > 9. && g.norm() < 15.5;
        }));
        REQUIRE(r.error == PaintSplitError::None);
        int comp = 0;
        for (int c = 1; c < int(r.num_components()); ++c)
            if (r.area[size_t(c)] > r.area[size_t(comp)])
                comp = c;
        const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(mesh, r, { comp }, r7_projected());
        REQUIRE(m.ok());
        // The piece is the badge's alone, and the blob went whole to the body (the booleans may leave hairline slivers
        // along the blob, which the keep-connected rule returns to the body).
        const PaintSplitMultiPieces alone = paint_split_assign_nearest_multi(b.mesh, b.region, { 0 }, r7_projected());
        REQUIRE(alone.ok());
        CHECK_THAT(m.piece_volume[0], WithinRel(alone.piece_volume[0], 1e-3));
        CHECK_THAT(m.body_volume + m.loose_volume, WithinRel(alone.body_volume + alone.loose_volume + its_volume(blob), 1e-4));
        CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-6));
    }
}

TEST_CASE("Paint split R7b: a wrapped band seen along one view stays near its skin instead of crossing the part", "[PaintSplit][PaintSplitR7]")
{
    // A band round a cylinder (r 10, painted 11..19 mm up), cut along a view looking down +X. Before R7b its silhouette
    // was the whole band seen side-on, and the prism ran from the front to 2 mm behind the band's far side: through the
    // cylinder. Now the half facing the view goes along it, the far half along its own directions, each 2 mm deep.
    const indexed_triangle_set cyl = r7_cylinder(10., 30., 90, 60);
    const PaintSplitRegion     r   = paint_split_region(cyl, r7_mask_where(cyl, [&](int i, const Vec3d& g) {
        return std::abs(g.z() - 15.) < 4. && std::abs(its_face_normal(cyl, i).z()) < 0.5;
    }));
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() == 1);
    PaintSplitSkinParams p = r7_projected();
    p.proj_dir             = Vec3d::UnitX();
    p.proj_dir_signed      = true;
    const PaintSplitClaim c = paint_split_nearest_cutter(cyl, r, 0, p);
    REQUIRE(!c.mesh.indices.empty());
    CHECK_FALSE(c.stats.proj_fallback);
    CHECK(c.stats.proj_dir.isApprox(Vec3d::UnitX()));
    CHECK(c.stats.proj_patches >= 2);
    CHECK(c.stats.proj_patches_own >= 1);
    CHECK(c.stats.proj_patches_own < c.stats.proj_patches);
    const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(cyl, r, { 0 }, p);
    REQUIRE(m.ok());
    r7_require_closed(m.pieces[0]);
    r7_require_closed(m.body);
    CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-6));
    // Nothing of the piece lies more than the floor (2 mm, measured along a direction at most 60 degrees off the
    // radius, so less radially) inside the skin: the cylinder's core stays with the body.
    double rmin = 10.;
    for (const Vec3f& v : m.pieces[0].vertices)
        rmin = std::min(rmin, std::hypot(double(v.x()), double(v.y())));
    CHECK(rmin > 7.7);
    CHECK(m.body_volume > R7_PI * 7.7 * 7.7 * 30.);
    // The same with Region: the band is cut as patches along their own directions only.
    const PaintSplitClaim cr = paint_split_nearest_cutter(cyl, r, 0, r7_projected());
    REQUIRE(!cr.mesh.indices.empty());
    CHECK(cr.stats.proj_patches >= 3);
    CHECK(cr.stats.proj_patches_own == cr.stats.proj_patches);
}

TEST_CASE("Paint split R7b: a region no projection fits falls back to the nearest skin", "[PaintSplit][PaintSplitR7]")
{
    // A band round a sphere needs at least three patches; allowed one, it cannot be projected, and the region is cut by
    // the nearest skin instead of being refused.
    const indexed_triangle_set sph = its_make_sphere(15., 2. * R7_PI / 64.);
    const PaintSplitRegion     r   = paint_split_region(sph, r7_mask_where(sph, [&](int, const Vec3d& g) { return std::abs(g.z()) < 4.; }));
    REQUIRE(r.error == PaintSplitError::None);
    PaintSplitSkinParams p = r7_projected();
    p.proj_max_patches     = 1;
    const PaintSplitClaim c = paint_split_nearest_cutter(sph, r, 0, p);
    CHECK(c.error == PaintSplitError::None);
    REQUIRE(!c.mesh.indices.empty());
    CHECK(c.stats.proj_fallback);
    CHECK(c.stats.proj_outline == 0);
    const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(sph, r, { 0 }, p);
    REQUIRE(m.ok());
    CHECK(m.claims[0].proj_fallback);
    CHECK_THAT(m.piece_volume[0] + m.body_volume + m.loose_volume, WithinRel(m.source_volume, 1e-6));
}

TEST_CASE("Paint split R7: the style is part of a claim's key, and the nearest skin's key ignores the projected settings", "[PaintSplit][PaintSplitR7]")
{
    const R7Badge        b    = r7_badge();
    const PaintSplitPart part = paint_split_prepare_part(b.mesh);
    REQUIRE(part.ok);
    PaintSplitSkinParams nsk, nsk2 = PaintSplitSkinParams(), proj = r7_projected(), proj2 = r7_projected(3.);
    nsk2.proj_depth  = 7.;
    nsk2.proj_smooth = 2.;
    const uint64_t kn = paint_split_claim_key(part, b.region, 0, nsk), kn2 = paint_split_claim_key(part, b.region, 0, nsk2);
    const uint64_t kp = paint_split_claim_key(part, b.region, 0, proj), kp2 = paint_split_claim_key(part, b.region, 0, proj2);
    CHECK(kn == kn2);
    CHECK(kn != kp);
    CHECK(kp != kp2);
    // A projected claim handed to Apply is reused, not computed again.
    auto cached = std::make_shared<const PaintSplitClaim>(paint_split_nearest_cutter(part, b.region, 0, proj));
    const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(b.mesh, b.region, { 0 }, proj, { cached });
    REQUIRE(m.ok());
    CHECK(m.claims_reused == 1);
}


// ------------------------------------------------------------------------------------------------ R7c Shell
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
    CHECK(less > 25.);
    CHECK(less < 70.);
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

void r7_measure(const std::string& name, const indexed_triangle_set& mesh, const PaintSplitRegion& r, int comp, const char* dump)
{
    const PaintSplitPart part = paint_split_prepare_part(mesh);
    if (!part.ok) {
        WARN(name << ": the part could not be prepared");
        return;
    }
    double     coherence = 0.;
    const Vec3d nrm      = paint_split_region_normal(r, comp, &coherence);
    WARN(name << ": " << r.loops[size_t(comp)].size() << " edge(s), area " << r.area[size_t(comp)] << " mm2, normal coherence " << coherence
              << " (" << nrm.transpose() << ")");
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
    // R7b: Projected end to end (the one-pass cut with the keep-connected rule), by direction. "ok" = the split
    // succeeded with closed pieces and conserved volume; the old (R7) rule refused Region below coherence 0.25.
    {
        WARN("  R7 rule: Region " << (coherence < 0.25 ? "refused (EdgeOn)" : "projected"));
        auto closed = [](const indexed_triangle_set& its) {
            std::map<std::pair<int, int>, int> use;
            for (const Vec3i32& t : its.indices)
                for (int k = 0; k < 3; ++k)
                    ++use[{ std::min(t[k], t[(k + 1) % 3]), std::max(t[k], t[(k + 1) % 3]) }];
            for (const auto& [e, n] : use)
                if (n != 2)
                    return false;
            return true;
        };
        struct Dir { const char* name; Vec3d d; bool sign; };
        for (const Dir& d : { Dir{ "region", Vec3d::Zero(), false }, Dir{ "view +Y", Vec3d::UnitY(), true }, Dir{ "view -Y", -Vec3d::UnitY(), true },
                              Dir{ "axis X", Vec3d::UnitX(), false }, Dir{ "axis Z", Vec3d::UnitZ(), false } }) {
            PaintSplitSkinParams p = r7_projected();
            p.proj_dir             = d.d;
            p.proj_dir_signed      = d.sign;
            const PaintSplitClaim c = timed(p, secs);
            const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(part.mesh, r, { comp }, p);
            const bool ok = m.ok() && !m.pieces.empty() && closed(m.pieces[0]) && closed(m.body) &&
                            std::abs(m.piece_volume[0] + m.body_volume + m.loose_volume - m.source_volume) <= 1e-5 * m.source_volume;
            WARN("  R7b " << d.name << ": " << (ok ? "ok" : "FAILED") << (c.stats.proj_fallback ? " (nearest skin fallback)" : "") << ", "
                          << c.stats.proj_patches << " patches (" << c.stats.proj_patches_own << " own), " << c.stats.proj_smooth_reduced
                          << " smoothing lowered, piece " << (m.ok() ? m.piece_volume[0] : 0.) << " mm3, returned " << m.returned_components
                          << ", error " << paint_split_error_message(m.error));
            if (!c.stats.proj_fallback)
                run(std::string("R7b ") + d.name, c, secs, &c.stats.proj_dirs);
        }
    }
    if (std::getenv("PAINT_SPLIT_R7B_ONLY") != nullptr)
        return;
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
    for (double smooth : { 0.5, 1.0, 0. }) {
        const PaintSplitClaim c = timed(r7_projected(2., smooth), secs);
        run("projected smooth " + std::to_string(smooth).substr(0, 3), c, secs, &c.stats.proj_dirs);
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
// PAINT_SPLIT_SHELL_MODES=<comma list of auto, nearest2, projected, shell, shell0> (default all but shell0).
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
    const std::vector<std::string> modes = list_of(std::getenv("PAINT_SPLIT_SHELL_MODES"), "auto,nearest2,projected,shell");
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
            double      coh = 0.;
            const Vec3d nrm = paint_split_region_normal(r, comp, &coh);
            WARN("patch " << n << ": state " << s << ", " << r.num_components() << " component(s), area " << r.area[size_t(comp)] << " mm2, bbox "
                          << rb.min.transpose() << " .. " << rb.max.transpose() << ", normal " << nrm.transpose() << " (coherence " << coh << ")");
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
                if (mode == "nearest2")
                    p.depth = 2.;
                else if (mode == "projected")
                    p = r7_projected();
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
                          << (m.claims[0].proj_fallback ? ", nearest skin fallback" : "") << "; cores " << m.claims[0].shell_cores << " filled "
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
