// Paint Split membrane cutter, P0 spike (tests/design_paint_split_cutter_solid.md, section 11 "P0"): a HIDDEN harness, no
// engine change. For every capped paint loop it builds the design's membrane (section 3.2): the loop's best-fit plane, a
// smoothed seam curve, its projection G checked for simplicity, a soap film over G (Laplace), the key profile
// h = b + s tan(theta) min(rho, K) with a 1 mm skirt, thickened 0.8 mm towards the body into a prism (the blade). The
// blades of a region are handed to the existing one-pass cut as a complement claim (piece = part - blades, decomposed, the
// components carrying the selection kept; the rest = part - pieces), so the cut, the keep rule and every downstream number
// are the engine's own. The same region is also cut by today's R7h Shell path, and both are measured the same way.
//
// Run by hand (nothing runs by default):
//   PAINT_SPLIT_GRINCH=<3mf> PSM_DUMP=<dir> libslic3r_tests "[PaintSplitMembraneP0]"
//   PSM_PICK=7 (patches measured in full), PSM_MODES=m2_0,m2_20,... (m = membrane, s = R7h Shell; <depth>_<taper>[o][k<key>]),
//   PSM_GATE_MODE=m2_20k6 (the mode every patch's parting test runs at), PSM_SKIRT, PSM_THICK, PSM_STEP, PSM_TAUBIN,
//   PSM_SEAM_CLAMP, PSM_GRID, PSM_GRID_FINE, PSM_FINE_BAND, PSM_SMIN, PSM_EDGE_DEG, PSM_SELFX=0/1, PSM_R7H=0 (skip R7h).
//   "[PaintSplitMembraneCyl]": the same on the R7h test's cylinder (r 8, painted above z 20), analytic lean and wedge.
#include <catch2/catch.hpp>

#include <libslic3r/AABBMesh.hpp>
#include <libslic3r/ClipperUtils.hpp>
#include <libslic3r/MeshBoolean.hpp>
#include <libslic3r/Model.hpp>
#include <libslic3r/PaintSplit.hpp>
#include <libslic3r/PaintSplitEngine.hpp>
#include <libslic3r/PaintSplitPreview.hpp>
#include <libslic3r/Polygon.hpp>
#include <libslic3r/PrintConfig.hpp>
#include <libslic3r/Triangulation.hpp>
#include <libslic3r/TriangleMesh.hpp>
#include <libslic3r/TriangleSelector.hpp>

#include <Eigen/Eigenvalues>
#include <Eigen/Sparse>
#include <Eigen/SparseCholesky>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

using namespace Slic3r;

namespace {

const double PSM_PI = 3.14159265358979323846;

using PsmClock = std::chrono::steady_clock;
double psm_secs(PsmClock::time_point t0) { return std::chrono::duration<double>(PsmClock::now() - t0).count(); }

double psm_env(const char* name, double dflt)
{
    const char* v = std::getenv(name);
    return v != nullptr && *v != 0 ? std::atof(v) : dflt;
}

std::vector<std::string> psm_list(const char* env, const std::string& dflt)
{
    std::vector<std::string> out;
    const char*              v = std::getenv(env);
    std::string              s = v != nullptr && *v != 0 ? std::string(v) : dflt, cur;
    for (char ch : s + ",")
        if (ch == ',') {
            if (!cur.empty())
                out.push_back(cur);
            cur.clear();
        } else
            cur += ch;
    return out;
}

void psm_dump_obj(const std::string& path, const indexed_triangle_set& its)
{
    std::ofstream f(path);
    for (const Vec3f& v : its.vertices)
        f << "v " << v.x() << " " << v.y() << " " << v.z() << "\n";
    for (const Vec3i32& t : its.indices)
        f << "f " << t[0] + 1 << " " << t[1] + 1 << " " << t[2] + 1 << "\n";
}

void psm_dump_line(const std::string& path, const std::vector<Vec3d>& pts)
{
    std::ofstream f(path);
    for (const Vec3d& p : pts)
        f << "v " << p.x() << " " << p.y() << " " << p.z() << "\n";
    f << "l";
    for (size_t i = 0; i <= pts.size(); ++i)
        f << " " << (i % pts.size()) + 1;
    f << "\n";
}

double psm_tri_area(const indexed_triangle_set& its, size_t f)
{
    const Vec3i32& t = its.indices[f];
    return 0.5 * double((its.vertices[t[1]] - its.vertices[t[0]]).cross(its.vertices[t[2]] - its.vertices[t[0]]).norm());
}
Vec3d psm_tri_c(const indexed_triangle_set& its, size_t f)
{
    const Vec3i32& t = its.indices[f];
    return ((its.vertices[t[0]] + its.vertices[t[1]] + its.vertices[t[2]]) / 3.f).cast<double>();
}
double psm_volume(const indexed_triangle_set& its)
{
    double v = 0.;
    for (const Vec3i32& t : its.indices)
        v += its.vertices[t[0]].cast<double>().dot(its.vertices[t[1]].cast<double>().cross(its.vertices[t[2]].cast<double>()));
    return v / 6.;
}

// Open edges and edges used more than twice (0 / 0 = watertight 2-manifold by edges).
std::pair<size_t, size_t> psm_open_edges(const indexed_triangle_set& its)
{
    std::map<std::pair<int, int>, int> use;
    for (const Vec3i32& t : its.indices)
        for (int k = 0; k < 3; ++k)
            ++use[{ std::min(t[k], t[(k + 1) % 3]), std::max(t[k], t[(k + 1) % 3]) }];
    size_t once = 0, many = 0;
    for (const auto& [e, n] : use) {
        once += n == 1;
        many += n > 2;
    }
    return { once, many };
}

// A cut surface's pieces by edges (the R7 harness's r7_cut_stats measure): area, and the area in pieces under 5 % of the
// largest (crumbs).
struct PsmCutStats
{
    double area{ 0. }, small_area{ 0. };
    size_t comps{ 0 }, small_comps{ 0 };
};
PsmCutStats psm_cut_stats(const indexed_triangle_set& its)
{
    PsmCutStats out;
    // Weld by position first (exports duplicate vertices along property seams).
    std::map<std::tuple<float, float, float>, int> weld;
    std::vector<int>                               vid(its.vertices.size());
    for (size_t i = 0; i < its.vertices.size(); ++i) {
        const auto key = std::make_tuple(its.vertices[i].x(), its.vertices[i].y(), its.vertices[i].z());
        auto       it  = weld.emplace(key, int(weld.size())).first;
        vid[i]         = it->second;
    }
    std::map<std::pair<int, int>, std::vector<int>> edges;
    for (size_t f = 0; f < its.indices.size(); ++f)
        for (int k = 0; k < 3; ++k) {
            const int a = vid[size_t(its.indices[f][k])], b = vid[size_t(its.indices[f][(k + 1) % 3])];
            edges[{ std::min(a, b), std::max(a, b) }].push_back(int(f));
        }
    std::vector<int> parent(its.indices.size());
    for (size_t f = 0; f < parent.size(); ++f)
        parent[f] = int(f);
    auto find = [&parent](int x) {
        while (parent[size_t(x)] != x)
            x = parent[size_t(x)] = parent[size_t(parent[size_t(x)])];
        return x;
    };
    for (const auto& [e, fs] : edges)
        for (size_t k = 1; k < fs.size(); ++k)
            parent[size_t(find(fs[k]))] = find(fs[0]);
    std::map<int, double> comp_area;
    for (size_t f = 0; f < its.indices.size(); ++f) {
        const double a = psm_tri_area(its, f);
        out.area += a;
        comp_area[find(int(f))] += a;
    }
    double big = 0.;
    for (const auto& [c, a] : comp_area)
        big = std::max(big, a);
    out.comps = comp_area.size();
    for (const auto& [c, a] : comp_area)
        if (a < 0.05 * big)
            ++out.small_comps, out.small_area += a;
    return out;
}

// ------------------------------------------------------------------------------------------------ parameters
struct PsmParams
{
    double step{ 0.5 };       // seam resampling (mm)
    int    taubin{ 6 };       // Taubin passes on the seam (lambda 0.5 / mu -0.53)
    double seam_clamp{ 0.5 }; // the seam stays within this of the resampled paint line (mm)
    double grid{ 0.5 };       // inner points (mm)
    double grid_fine{ 0.25 }; // within fine_band of the rim and in the skirt
    double fine_band{ 1.0 };
    double skirt{ 1.0 };      // E (mm)
    double thick{ 0.8 };      // t (mm)
    double smin{ 0.3 };       // the band-to-top crease rounding (mm)
    double edge_deg{ 15. };   // the seam's tangent must make more than this with the plane's normal
    bool   selfx{ true };     // CGAL self-intersection check of every blade
    double depth_r{ 2. };     // the gather radius for the selected skin's normal (R7h: clamp(Depth, 0.6, 2))

    static PsmParams from_env()
    {
        PsmParams p;
        p.step       = psm_env("PSM_STEP", p.step);
        p.taubin     = int(psm_env("PSM_TAUBIN", p.taubin));
        p.seam_clamp = psm_env("PSM_SEAM_CLAMP", p.seam_clamp);
        p.grid       = psm_env("PSM_GRID", p.grid);
        p.grid_fine  = psm_env("PSM_GRID_FINE", p.grid_fine);
        p.fine_band  = psm_env("PSM_FINE_BAND", p.fine_band);
        p.skirt      = psm_env("PSM_SKIRT", p.skirt);
        p.thick      = psm_env("PSM_THICK", p.thick);
        p.smin       = psm_env("PSM_SMIN", p.smin);
        p.edge_deg   = psm_env("PSM_EDGE_DEG", p.edge_deg);
        p.selfx      = psm_env("PSM_SELFX", 1.) != 0.;
        return p;
    }
};

// A harness mode: m (membrane) or s (R7h Shell) or c (option C: R7h's walls, the membrane as the cap; engine flag
// PaintSplitSkinParams::membrane), <depth>_<taper>[o][k<key>]; c modes also take w (Key-deep walls, flat membrane), l (the
// walls' lengths smoothed), f (Key fallback allowed), n (no rim smoothing). Knobs from PSC_* (see psm_cap_from_env).
struct PsmMode
{
    std::string          name;
    bool                 membrane{ false };
    bool                 capc{ false };
    PaintSplitSkinParams p;
};
PaintSplitSkinParams::MembraneCap psm_cap_from_env()
{
    PaintSplitSkinParams::MembraneCap c;
    c.on           = true;
    c.key_walls    = psm_env("PSC_KEY_WALLS", 0.) != 0.;
    c.skirt        = psm_env("PSC_SKIRT", c.skirt);
    c.thick        = psm_env("PSC_THICK", c.thick);
    c.grid         = psm_env("PSC_GRID", c.grid);
    c.grid_fine    = psm_env("PSC_GRID_FINE", c.grid_fine);
    c.fine_band    = psm_env("PSC_FINE_BAND", c.fine_band);
    c.smin         = psm_env("PSC_SMIN", c.smin);
    c.eps          = psm_env("PSC_EPS", c.eps);
    c.past         = psm_env("PSC_PAST", c.past);
    c.taubin       = int(psm_env("PSC_TAUBIN", c.taubin));
    c.smooth_len   = psm_env("PSC_SMOOTH_LEN", 0.) != 0.;
    c.key_fallback = psm_env("PSC_KEY_FALLBACK", 0.) != 0.;
    c.one_side_max = psm_env("PSC_ONE_SIDE", c.one_side_max);
    return c;
}
bool psm_parse_mode(const std::string& m, PsmMode& out)
{
    if (m.size() < 4 || (m[0] != 's' && m[0] != 'm' && m[0] != 'c') || !std::isdigit(static_cast<unsigned char>(m[1])))
        return false;
    const size_t us = m.find('_');
    if (us == std::string::npos)
        return false;
    size_t e = us + 1;
    while (e < m.size() && (std::isdigit(static_cast<unsigned char>(m[e])) || m[e] == '.'))
        ++e;
    if (e == us + 1)
        return false;
    out.name            = m;
    out.membrane        = m[0] == 'm';
    out.p               = PaintSplitSkinParams();
    out.p.style         = PaintSplitStyle::Shell;
    out.p.depth         = std::stod(m.substr(1, us - 1));
    out.p.taper_pct     = std::stod(m.substr(us + 1, e - us - 1));
    out.p.shell_enclose = 0.55;
    out.p.taper_out     = m.find('o', e) != std::string::npos;
    if (const size_t k = m.find('k', e); k != std::string::npos && k + 1 < m.size())
        out.p.key_depth = std::stod(m.substr(k + 1));
    if (out.membrane)
        out.p.simplify = 0.; // the one-pass cut must not simplify the blades
    out.capc = m[0] == 'c';
    if (out.capc) {
        out.p.membrane = psm_cap_from_env();
        const std::string tail = m.substr(e);
        if (tail.find('w') != std::string::npos)
            out.p.membrane.key_walls = true;
        if (tail.find('l') != std::string::npos)
            out.p.membrane.smooth_len = true;
        if (tail.find('f') != std::string::npos)
            out.p.membrane.key_fallback = true;
        if (tail.find('n') != std::string::npos)
            out.p.membrane.taubin = 0;
    }
    return true;
}

// ------------------------------------------------------------------------------------------------ the selected skin
// Area-weighted normals and centroids of one component's selected facets, bucketed in 2 mm cells.
struct PsmSkinGrid
{
    struct F { Vec3d c, n; double a; };
    std::unordered_map<int64_t, std::vector<F>> cells;
    double                                      cell{ 2. };
    static int64_t key(int i, int j, int k) { return (int64_t(i + 100000) * 200003 + int64_t(j + 100000)) * 200003 + int64_t(k + 100000); }
    void add(const Vec3d& c, const Vec3d& n, double a)
    {
        cells[key(int(std::floor(c.x() / cell)), int(std::floor(c.y() / cell)), int(std::floor(c.z() / cell)))].push_back({ c, n, a });
    }
    // Sum within r of p: area x normal, area x centroid, area.
    void gather(const Vec3d& p, double r, Vec3d& an, Vec3d& ac, double& a) const
    {
        an = ac = Vec3d::Zero();
        a       = 0.;
        const int rr = int(std::ceil(r / cell));
        const int i0 = int(std::floor(p.x() / cell)), j0 = int(std::floor(p.y() / cell)), k0 = int(std::floor(p.z() / cell));
        for (int di = -rr; di <= rr; ++di)
            for (int dj = -rr; dj <= rr; ++dj)
                for (int dk = -rr; dk <= rr; ++dk) {
                    auto it = cells.find(key(i0 + di, j0 + dj, k0 + dk));
                    if (it == cells.end())
                        continue;
                    for (const F& f : it->second)
                        if ((f.c - p).squaredNorm() <= r * r)
                            an += f.a * f.n, ac += f.a * f.c, a += f.a;
                }
    }
};

PsmSkinGrid psm_skin_grid(const PaintSplitRegion& r, int comp)
{
    PsmSkinGrid g;
    for (size_t f = 0; f < r.surface.indices.size(); ++f) {
        if (r.facet_comp[f] != comp)
            continue;
        const Vec3i32& t = r.surface.indices[f];
        const Vec3d    a = r.surface.vertices[t[0]].cast<double>(), b = r.surface.vertices[t[1]].cast<double>(), c = r.surface.vertices[t[2]].cast<double>();
        const Vec3d    cr = (b - a).cross(c - a);
        const double   ar = 0.5 * cr.norm();
        if (ar > 1e-14)
            g.add((a + b + c) / 3., cr.normalized(), ar);
    }
    return g;
}

// ------------------------------------------------------------------------------------------------ polylines
std::vector<Vec3d> psm_resample_closed(const std::vector<Vec3d>& in, double step)
{
    const size_t n = in.size();
    std::vector<double> s(n + 1, 0.);
    for (size_t i = 0; i < n; ++i)
        s[i + 1] = s[i] + (in[(i + 1) % n] - in[i]).norm();
    const double L = s[n];
    const size_t m = std::max<size_t>(12, size_t(std::round(L / step)));
    std::vector<Vec3d> out(m);
    size_t             j = 0;
    for (size_t k = 0; k < m; ++k) {
        const double t = L * double(k) / double(m);
        while (j + 1 < n && s[j + 1] < t)
            ++j;
        const double seg = s[j + 1] - s[j];
        const double a   = seg > 0. ? (t - s[j]) / seg : 0.;
        out[k]           = in[j] + a * (in[(j + 1) % n] - in[j]);
    }
    return out;
}

double psm_dist_polyline(const Vec3d& p, const std::vector<Vec3d>& poly)
{
    double       best = std::numeric_limits<double>::max();
    const size_t n    = poly.size();
    for (size_t i = 0; i < n; ++i) {
        const Vec3d& a  = poly[i];
        const Vec3d  ab = poly[(i + 1) % n] - a;
        const double l2 = ab.squaredNorm();
        const double t  = l2 > 0. ? std::clamp((p - a).dot(ab) / l2, 0., 1.) : 0.;
        best            = std::min(best, (p - (a + t * ab)).squaredNorm());
    }
    return std::sqrt(best);
}

// 2D distance from q to the closed polygon g (mm), and the rim height interpolated at the nearest point.
double psm_dist2(const Vec2d& q, const std::vector<Vec2d>& g, const std::vector<double>* z, double* z_near)
{
    double       best = std::numeric_limits<double>::max(), zb = 0.;
    const size_t n    = g.size();
    for (size_t i = 0; i < n; ++i) {
        const Vec2d& a  = g[i];
        const Vec2d  ab = g[(i + 1) % n] - a;
        const double l2 = ab.squaredNorm();
        const double t  = l2 > 0. ? std::clamp((q - a).dot(ab) / l2, 0., 1.) : 0.;
        const double d  = (q - (a + t * ab)).squaredNorm();
        if (d < best) {
            best = d;
            if (z != nullptr)
                zb = (*z)[i] + t * ((*z)[(i + 1) % n] - (*z)[i]);
        }
    }
    if (z_near != nullptr)
        *z_near = zb;
    return std::sqrt(best);
}

bool psm_inside2(const Vec2d& q, const std::vector<Vec2d>& g)
{
    bool         in = false;
    const size_t n  = g.size();
    for (size_t i = 0, j = n - 1; i < n; j = i++)
        if ((g[i].y() > q.y()) != (g[j].y() > q.y()) &&
            q.x() < (g[j].x() - g[i].x()) * (q.y() - g[i].y()) / (g[j].y() - g[i].y()) + g[i].x())
            in = !in;
    return in;
}

double psm_cross2(const Vec2d& a, const Vec2d& b) { return a.x() * b.y() - a.y() * b.x(); }

bool psm_seg_cross(const Vec2d& a, const Vec2d& b, const Vec2d& c, const Vec2d& d)
{
    const double d1 = psm_cross2(b - a, c - a), d2 = psm_cross2(b - a, d - a), d3 = psm_cross2(d - c, a - c), d4 = psm_cross2(d - c, b - c);
    return ((d1 > 0.) != (d2 > 0.)) && ((d3 > 0.) != (d4 > 0.)) && d1 != 0. && d2 != 0. && d3 != 0. && d4 != 0.;
}

// Self-crossings of a closed 2D polygon (non-adjacent segments), bucketed.
size_t psm_self_crossings(const std::vector<Vec2d>& g)
{
    const size_t n = g.size();
    if (n < 4)
        return 0;
    double lmax = 0.;
    for (size_t i = 0; i < n; ++i)
        lmax = std::max(lmax, (g[(i + 1) % n] - g[i]).norm());
    const double cell = std::max(lmax, 0.5);
    std::unordered_map<int64_t, std::vector<size_t>> buckets;
    auto key = [](int i, int j) { return int64_t(i + 1000000) * 2000003 + int64_t(j + 1000000); };
    for (size_t i = 0; i < n; ++i) {
        const Vec2d &a = g[i], &b = g[(i + 1) % n];
        for (int x = int(std::floor(std::min(a.x(), b.x()) / cell)); x <= int(std::floor(std::max(a.x(), b.x()) / cell)); ++x)
            for (int y = int(std::floor(std::min(a.y(), b.y()) / cell)); y <= int(std::floor(std::max(a.y(), b.y()) / cell)); ++y)
                buckets[key(x, y)].push_back(i);
    }
    std::set<std::pair<size_t, size_t>> hits;
    for (const auto& [k, segs] : buckets)
        for (size_t x = 0; x < segs.size(); ++x)
            for (size_t y = x + 1; y < segs.size(); ++y) {
                const size_t i = std::min(segs[x], segs[y]), j = std::max(segs[x], segs[y]);
                if (j == i + 1 || (i == 0 && j == n - 1))
                    continue;
                if (psm_seg_cross(g[i], g[(i + 1) % n], g[j], g[(j + 1) % n]))
                    hits.insert({ i, j });
            }
    return hits.size();
}

// ------------------------------------------------------------------------------------------------ classification
enum class PsmKind { Capped, Island, Open };
const char* psm_kind_name(PsmKind k) { return k == PsmKind::Capped ? "capped" : k == PsmKind::Island ? "island" : "open"; }

struct PsmLoopClass
{
    PsmKind            kind{ PsmKind::Open };
    double             ratio{ 0. };   // smallest eigenvalue of sum(I - d0 d0^T) over n (capped at >= 0.25)
    Vec3d              ruling_n{ Vec3d::UnitZ() }; // the direction the square rulings avoid most (a limb's axis)
    std::vector<Vec3d> line;          // the paint line resampled at the seam step
    double             outside_share{ 0. }; // open loops: share of samples whose selected side faces away from the loop's centre
};

// R7h's capped test (PaintSplitField.cpp :1857-1898), re-implemented: the square inward ruling per sample from the selected
// skin's normal gathered nearby and smoothed along the line; capped when they converge.
PsmLoopClass psm_classify(const PaintSplitLoop& loop, const PsmSkinGrid& skin, const PsmParams& prm)
{
    PsmLoopClass out;
    std::vector<Vec3d> raw;
    for (const DrawCutSample& s : loop.pts)
        raw.push_back(s.pos);
    out.line       = psm_resample_closed(raw, prm.step);
    const size_t n = out.line.size();
    std::vector<Vec3d> ns(n, Vec3d::Zero()), side(n, Vec3d::Zero());
    for (size_t i = 0; i < n; ++i) {
        Vec3d  an, ac;
        double a = 0.;
        for (double r = prm.depth_r; r <= 8. * prm.depth_r; r *= 2.) {
            skin.gather(out.line[i], r, an, ac, a);
            if (a > 0.)
                break;
        }
        if (a > 0.)
            ns[i] = an.normalized(), side[i] = ac / a - out.line[i];
        else
            ns[i] = loop.pts.front().normal, side[i] = loop.inward;
    }
    // Smoothed along the line over 2 mm.
    const int w = std::max(1, int(std::round(1.0 / prm.step)));
    auto smooth = [&](const std::vector<Vec3d>& v) {
        std::vector<Vec3d> o(n, Vec3d::Zero());
        for (size_t i = 0; i < n; ++i)
            for (int k = -w; k <= w; ++k)
                o[i] += v[(i + n + size_t(k + int(n))) % n];
        return o;
    };
    ns   = smooth(ns);
    side = smooth(side);
    Eigen::Matrix3d A0 = Eigen::Matrix3d::Zero(), D0 = Eigen::Matrix3d::Zero();
    Vec3d           cen = Vec3d::Zero();
    for (const Vec3d& p : out.line)
        cen += p;
    cen /= double(n);
    Eigen::Matrix3d cov = Eigen::Matrix3d::Zero();
    for (const Vec3d& p : out.line)
        cov += (p - cen) * (p - cen).transpose();
    Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> pca(cov);
    const Vec3d pn = pca.eigenvectors().col(0);
    size_t      outside = 0;
    for (size_t i = 0; i < n; ++i) {
        Vec3d t = out.line[(i + 1) % n] - out.line[(i + n - 1) % n];
        t.normalize();
        Vec3d nS = ns[i].squaredNorm() > 1e-12 ? Vec3d(ns[i].normalized()) : Vec3d::UnitZ();
        Vec3d d0 = -(nS - nS.dot(t) * t);
        if (d0.squaredNorm() < 1e-12)
            d0 = -nS;
        d0.normalize();
        A0 += Eigen::Matrix3d::Identity() - d0 * d0.transpose();
        D0 += d0 * d0.transpose();
        // Island test: is the selection on the far side of the line from the loop's centre (in the loop's plane)?
        Vec3d rr = out.line[i] - cen;
        rr -= rr.dot(pn) * pn;
        Vec3d sd = side[i] - side[i].dot(pn) * pn;
        outside += rr.dot(sd) > 0.;
    }
    Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> es(A0), ed(D0);
    out.ratio         = es.eigenvalues()(0) / double(n);
    out.ruling_n      = ed.eigenvectors().col(0);
    out.outside_share = double(outside) / double(n);
    out.kind          = out.ratio >= 0.25 ? PsmKind::Capped : out.outside_share > 0.5 ? PsmKind::Island : PsmKind::Open;
    return out;
}

// ------------------------------------------------------------------------------------------------ the membrane
struct PsmLoop
{
    PsmLoopClass       cls;
    bool               simple{ false };
    std::string        plane;         // which plane passed: pca, rulings, pca1, pca2, or none
    std::string        fail;          // why no plane passed
    size_t             crossings{ 0 }; // of the best-fit plane's projection
    double             edge_on_deg{ 90. }; // smallest angle of the seam's tangent with that plane's normal
    double             proj_area{ 0. };
    double             seam_dev_max{ 0. }, seam_dev_p95{ 0. }; // seam curve from the paint line
    double             stair_max{ 0. };                         // paint line from the seam curve
    std::vector<Vec3d> seam;
    Vec3d              c{ Vec3d::Zero() }, n{ Vec3d::UnitZ() };
    indexed_triangle_set blade;
    size_t             open_e{ 0 }, many_e{ 0 };
    bool               selfx{ false };
    bool               selfx_checked{ false };
    double             blade_volume{ 0. };
    double             build_s{ 0. };
    double             h_max{ 0. }, h_min{ 0. }; // h - b over the inside
};

// The membrane and its blade for one capped loop; s = +1 In, -1 Out; key <= 0 = Full.
double psm_smin(double a, double b, double k)
{
    if (k <= 0.)
        return std::min(a, b);
    const double h = std::max(k - std::abs(a - b), 0.) / k;
    return std::min(a, b) - h * h * k * 0.25;
}

// Seam curve (3.2 step 2): the paint line resampled, Taubin-smoothed, held within seam_clamp of the resampled line.
std::vector<Vec3d> psm_seam(const std::vector<Vec3d>& line, const PsmParams& prm)
{
    const size_t       n = line.size();
    std::vector<Vec3d> p = line, q(n);
    for (int it = 0; it < prm.taubin; ++it)
        for (const double f : { 0.5, -0.53 }) {
            for (size_t i = 0; i < n; ++i)
                q[i] = p[i] + f * (0.5 * (p[(i + n - 1) % n] + p[(i + 1) % n]) - p[i]);
            p.swap(q);
        }
    for (size_t i = 0; i < n; ++i) {
        const Vec3d d = p[i] - line[i];
        if (d.norm() > prm.seam_clamp)
            p[i] = line[i] + d.normalized() * prm.seam_clamp;
    }
    return p;
}

// Projection of the seam onto the plane (c, n): 2D points (CCW once oriented), heights, and the checks of 3.2 step 3.
struct PsmProj
{
    Vec3d               u, w;
    std::vector<Vec2d>  g;
    std::vector<double> z;
    size_t              crossings{ 0 };
    double              edge_on_deg{ 90. };
};
PsmProj psm_project(const std::vector<Vec3d>& seam, const Vec3d& c, const Vec3d& n)
{
    PsmProj P;
    P.u = (std::abs(n.x()) < 0.9 ? Vec3d::UnitX() : Vec3d::UnitY()).cross(n).normalized();
    P.w = n.cross(P.u);
    const size_t m = seam.size();
    for (const Vec3d& p : seam) {
        const Vec3d d = p - c;
        P.g.emplace_back(d.dot(P.u), d.dot(P.w));
        P.z.push_back(d.dot(n));
    }
    double edge = 90.;
    for (size_t i = 0; i < m; ++i) {
        Vec3d t = seam[(i + 1) % m] - seam[(i + m - 1) % m];
        if (t.squaredNorm() < 1e-18)
            continue;
        t.normalize();
        edge = std::min(edge, std::acos(std::min(1., std::abs(t.dot(n)))) * 180. / PSM_PI);
    }
    P.edge_on_deg = edge;
    P.crossings   = psm_self_crossings(P.g);
    double a = 0.;
    for (size_t i = 0; i < m; ++i)
        a += psm_cross2(P.g[i], P.g[(i + 1) % m]);
    if (a < 0.) {
        std::reverse(P.g.begin(), P.g.end());
        std::reverse(P.z.begin(), P.z.end());
    }
    return P;
}

Triangulation::Indices psm_cdt(const Points& pts, const std::vector<std::vector<uint32_t>>& rings)
{
    Triangulation::HalfEdges he;
    for (const std::vector<uint32_t>& r : rings)
        for (size_t i = 0; i < r.size(); ++i)
            he.emplace_back(r[i], r[(i + 1) % r.size()]);
    std::sort(he.begin(), he.end());
    he.erase(std::unique(he.begin(), he.end()), he.end());
    return Triangulation::triangulate(pts, he);
}

// The membrane and its blade for one capped loop; s = +1 In, -1 Out; key <= 0 = Full.
void psm_build(PsmLoop& L, const PaintSplitLoop& loop, double tan_t, double s, double key, const PsmParams& prm)
{
    const auto t0 = PsmClock::now();
    std::vector<Vec3d> raw;
    for (const DrawCutSample& q : loop.pts)
        raw.push_back(q.pos);
    L.seam = psm_seam(L.cls.line, prm);
    const size_t m = L.seam.size();
    // Seam against the paint line, both ways.
    {
        std::vector<double> d(m);
        for (size_t i = 0; i < m; ++i)
            d[i] = psm_dist_polyline(L.seam[i], raw);
        std::sort(d.begin(), d.end());
        L.seam_dev_max = d.back();
        L.seam_dev_p95 = d[size_t(0.95 * double(m - 1))];
        for (const Vec3d& p : raw)
            L.stair_max = std::max(L.stair_max, psm_dist_polyline(p, L.seam));
    }
    // Plane candidates: best fit, the rulings' own, the other two principal planes.
    Vec3d cen = Vec3d::Zero();
    for (const Vec3d& p : L.seam)
        cen += p;
    cen /= double(m);
    Eigen::Matrix3d cov = Eigen::Matrix3d::Zero();
    for (const Vec3d& p : L.seam)
        cov += (p - cen) * (p - cen).transpose();
    Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> pca(cov);
    const std::vector<std::pair<std::string, Vec3d>> cands{ { "pca", pca.eigenvectors().col(0) },
                                                            { "rulings", L.cls.ruling_n },
                                                            { "pca1", pca.eigenvectors().col(1) },
                                                            { "pca2", pca.eigenvectors().col(2) } };
    const double edge_cos_limit = prm.edge_deg;
    PsmProj      P;
    Vec3d        n = Vec3d::Zero();
    for (size_t ci = 0; ci < cands.size(); ++ci) {
        Vec3d nn = cands[ci].second.normalized();
        // Into the piece: the loop's inward vector, else the selected skin's side.
        if (nn.dot(loop.inward) < 0.)
            nn = -nn;
        PsmProj pp = psm_project(L.seam, cen, nn);
        if (ci == 0)
            L.crossings = pp.crossings, L.edge_on_deg = pp.edge_on_deg;
        if (pp.crossings == 0 && pp.edge_on_deg > edge_cos_limit) {
            P       = std::move(pp);
            n       = nn;
            L.plane = cands[ci].first;
            break;
        }
        if (ci == 0) {
            std::ostringstream os;
            os << "best fit: " << pp.crossings << " crossing(s), tangent " << pp.edge_on_deg << " deg off the normal";
            L.fail = os.str();
        }
    }
    if (L.plane.empty()) {
        L.plane   = "none";
        L.build_s = psm_secs(t0);
        return;
    }
    L.simple = true;
    L.c      = cen;
    L.n      = n;
    const std::vector<Vec2d>&  G = P.g;
    const std::vector<double>& Z = P.z;
    {
        double a = 0.;
        for (size_t i = 0; i < m; ++i)
            a += psm_cross2(G[i], G[(i + 1) % m]);
        L.proj_area = 0.5 * a;
    }
    // ---- Vertices: G (0..m-1), inner points, outer skirt contour, skirt points.
    std::vector<Vec2d> V(G.begin(), G.end());
    BoundingBoxf       bb;
    for (const Vec2d& q : G)
        bb.merge(q);
    const double tol = 0.45 * prm.grid_fine;
    {
        // Fine near the rim, coarse beyond fine_band.
        for (const bool fine : { true, false }) {
            const double h = fine ? prm.grid_fine : prm.grid;
            for (double x = std::floor(bb.min.x() / h) * h; x <= bb.max.x(); x += h)
                for (double y = std::floor(bb.min.y() / h) * h; y <= bb.max.y(); y += h) {
                    const Vec2d q(x, y);
                    if (!psm_inside2(q, G))
                        continue;
                    const double d = psm_dist2(q, G, nullptr, nullptr);
                    if (fine ? (d < tol || d > prm.fine_band) : d <= prm.fine_band)
                        continue;
                    V.push_back(q);
                }
        }
    }
    const size_t n_in = V.size();
    // The skirt: G offset outwards by E, round joins (Clipper on scaled points).
    Polygon gpoly;
    for (const Vec2d& q : G)
        gpoly.points.emplace_back(coord_t(scale_(q.x())), coord_t(scale_(q.y())));
    const Polygons outs = offset(gpoly, float(scale_(prm.skirt)), ClipperLib::jtRound, scale_(0.02));
    if (outs.empty()) {
        L.fail    = "skirt offset failed";
        L.simple  = false;
        L.build_s = psm_secs(t0);
        return;
    }
    const Polygon* outer = &outs.front();
    for (const Polygon& o : outs)
        if (std::abs(o.area()) > std::abs(outer->area()))
            outer = &o;
    std::vector<Vec2d> O;
    for (const Point& p : outer->points)
        O.emplace_back(unscale<double>(p.x()), unscale<double>(p.y()));
    {
        double a = 0.;
        for (size_t i = 0; i < O.size(); ++i)
            a += psm_cross2(O[i], O[(i + 1) % O.size()]);
        if (a < 0.)
            std::reverse(O.begin(), O.end());
    }
    const size_t o0 = V.size();
    for (const Vec2d& q : O)
        V.push_back(q);
    const size_t s0 = V.size();
    {
        BoundingBoxf ob;
        for (const Vec2d& q : O)
            ob.merge(q);
        const double h = prm.grid_fine;
        for (double x = std::floor(ob.min.x() / h) * h; x <= ob.max.x(); x += h)
            for (double y = std::floor(ob.min.y() / h) * h; y <= ob.max.y(); y += h) {
                const Vec2d q(x, y);
                if (psm_inside2(q, G) || !psm_inside2(q, O))
                    continue;
                if (psm_dist2(q, G, nullptr, nullptr) < tol || psm_dist2(q, O, nullptr, nullptr) < tol)
                    continue;
                V.push_back(q);
            }
    }
    // ---- Triangulations: inside G, and the ring between O and G (G as a hole), sharing G's vertices.
    auto to_pts = [](const std::vector<Vec2d>& v, const std::vector<size_t>& ids) {
        Points out;
        for (size_t i : ids)
            out.emplace_back(coord_t(scale_(v[i].x())), coord_t(scale_(v[i].y())));
        return out;
    };
    std::vector<Vec3i32> tris; // global ids
    {
        std::vector<size_t> ids;
        for (size_t i = 0; i < n_in; ++i)
            ids.push_back(i);
        std::vector<uint32_t> rim;
        for (size_t i = 0; i < m; ++i)
            rim.push_back(uint32_t(i));
        const Triangulation::Indices t = psm_cdt(to_pts(V, ids), { rim });
        for (const Vec3i32& f : t)
            tris.emplace_back(f[0], f[1], f[2]);
    }
    const size_t n_inner_tris = tris.size();
    {
        std::vector<size_t> ids;
        for (size_t i = o0; i < V.size(); ++i)
            ids.push_back(i);
        for (size_t i = 0; i < m; ++i)
            ids.push_back(i);
        const size_t          nO = s0 - o0, nS = V.size() - s0;
        std::vector<uint32_t> contour, hole;
        for (size_t i = 0; i < nO; ++i)
            contour.push_back(uint32_t(i));
        for (size_t i = 0; i < m; ++i)
            hole.push_back(uint32_t(nO + nS + (m - 1 - i))); // G reversed: clockwise
        const Triangulation::Indices t = psm_cdt(to_pts(V, ids), { contour, hole });
        for (const Vec3i32& f : t)
            tris.emplace_back(int(ids[size_t(f[0])]), int(ids[size_t(f[1])]), int(ids[size_t(f[2])]));
    }
    // Counter-clockwise in (u, w).
    for (Vec3i32& f : tris)
        if (psm_cross2(V[size_t(f[1])] - V[size_t(f[0])], V[size_t(f[2])] - V[size_t(f[0])]) < 0.)
            std::swap(f[1], f[2]);
    const size_t nv = V.size();
    // ---- The soap film b over G (cotangent Laplacian, rim fixed at Z).
    std::vector<double> b(nv, 0.);
    for (size_t i = 0; i < m; ++i)
        b[i] = Z[i];
    {
        const size_t nu = n_in - m;
        if (nu > 0) {
            std::vector<Eigen::Triplet<double>> trip;
            Eigen::VectorXd                     rhs = Eigen::VectorXd::Zero(Eigen::Index(nu));
            std::vector<double>                 diag(nu, 1e-9);
            for (size_t f = 0; f < n_inner_tris; ++f) {
                const Vec3i32& t = tris[f];
                for (int k = 0; k < 3; ++k) {
                    const size_t a = size_t(t[k]), i = size_t(t[(k + 1) % 3]), j = size_t(t[(k + 2) % 3]);
                    const Vec2d  e1 = V[i] - V[a], e2 = V[j] - V[a];
                    const double cr = std::abs(psm_cross2(e1, e2));
                    const double w  = std::max(1e-6, 0.5 * e1.dot(e2) / std::max(cr, 1e-12));
                    for (const auto& [x, y] : { std::make_pair(i, j), std::make_pair(j, i) }) {
                        if (x < m)
                            continue;
                        diag[x - m] += w;
                        if (y < m)
                            rhs(Eigen::Index(x - m)) += w * Z[y];
                        else
                            trip.emplace_back(Eigen::Index(x - m), Eigen::Index(y - m), -w);
                    }
                }
            }
            for (size_t i = 0; i < nu; ++i)
                trip.emplace_back(Eigen::Index(i), Eigen::Index(i), diag[i]);
            const Eigen::Index nn = Eigen::Index(nu);
            Eigen::SparseMatrix<double> A(nn, nn);
            A.setFromTriplets(trip.begin(), trip.end());
            Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> solver(A);
            const Eigen::VectorXd x = solver.solve(rhs);
            if (solver.info() == Eigen::Success)
                for (size_t i = 0; i < nu; ++i)
                    b[m + i] = x(Eigen::Index(i));
            else
                L.fail = "Laplace solve failed";
        }
    }
    // ---- Height field.
    const double kk = key > 0. ? key : std::numeric_limits<double>::max();
    std::vector<double> h(nv, 0.);
    L.h_max = -1e9, L.h_min = 1e9;
    for (size_t i = 0; i < nv; ++i) {
        if (i < n_in) {
            const double rho = i < m ? 0. : psm_dist2(V[i], G, nullptr, nullptr);
            const double kp  = key > 0. ? psm_smin(rho, kk, prm.smin) : rho;
            h[i]             = b[i] + s * tan_t * kp;
            L.h_max = std::max(L.h_max, h[i] - b[i]), L.h_min = std::min(L.h_min, h[i] - b[i]);
        } else {
            double       zr  = 0.;
            const double rho = -psm_dist2(V[i], G, &Z, &zr);
            h[i]             = s > 0. ? zr + std::min(tan_t, 1.) * rho : zr;
        }
    }
    // ---- The blade: top (h), bottom (h - t, the body's side), side quads round O.
    indexed_triangle_set& B = L.blade;
    B.vertices.reserve(2 * nv);
    for (size_t i = 0; i < nv; ++i)
        B.vertices.push_back((cen + P.u * V[i].x() + P.w * V[i].y() + n * h[i]).cast<float>());
    for (size_t i = 0; i < nv; ++i)
        B.vertices.push_back((cen + P.u * V[i].x() + P.w * V[i].y() + n * (h[i] - prm.thick)).cast<float>());
    const int off = int(nv);
    for (const Vec3i32& f : tris) {
        B.indices.emplace_back(f[0], f[1], f[2]);
        B.indices.emplace_back(f[0] + off, f[2] + off, f[1] + off);
    }
    const size_t nO = s0 - o0;
    for (size_t k = 0; k < nO; ++k) {
        const int a = int(o0 + k), bb2 = int(o0 + (k + 1) % nO);
        B.indices.emplace_back(a + off, bb2 + off, bb2);
        B.indices.emplace_back(a + off, bb2, a);
    }
    const auto oe   = psm_open_edges(B);
    L.open_e        = oe.first;
    L.many_e        = oe.second;
    L.blade_volume  = psm_volume(B);
    L.build_s       = psm_secs(t0);
    if (prm.selfx) {
        L.selfx         = MeshBoolean::cgal::does_self_intersect(TriangleMesh(B));
        L.selfx_checked = true;
    }
}

// ------------------------------------------------------------------------------------------------ one region, one mode
struct PsmCompPlan
{
    int                  comp{ -1 };
    std::vector<PsmLoop> loops;      // per region loop of the component
    double               sel_area{ 0. };
    double               share{ 0. }; // A_sel / (A_sel + sum of the capped loops' membrane areas)
    bool                 solid{ false };
    size_t               n_capped{ 0 }, n_island{ 0 }, n_open{ 0 }, n_simple{ 0 };
    indexed_triangle_set blades;
    double               build_s{ 0. };
};

PsmCompPlan psm_plan(const PaintSplitRegion& r, int comp, const PaintSplitSkinParams& p, const PsmParams& prm, bool build)
{
    PsmCompPlan out;
    const auto  t0 = PsmClock::now();
    out.comp       = comp;
    out.sel_area   = r.area[size_t(comp)];
    const PsmSkinGrid skin = psm_skin_grid(r, comp);
    const double      tn   = std::tan(paint_split_taper_angle(p.taper_pct));
    const double      s    = p.taper_out ? -1. : 1.;
    double            mem  = 0.;
    for (const PaintSplitLoop& loop : r.loops[size_t(comp)]) {
        PsmLoop L;
        L.cls = psm_classify(loop, skin, prm);
        if (L.cls.kind == PsmKind::Capped) {
            ++out.n_capped;
            psm_build(L, loop, tn, s, p.key_depth, prm);
            if (L.simple) {
                ++out.n_simple;
                mem += std::abs(L.proj_area);
            }
        } else if (L.cls.kind == PsmKind::Island)
            ++out.n_island;
        else
            ++out.n_open;
        out.loops.push_back(std::move(L));
    }
    out.share = out.sel_area / std::max(1e-9, out.sel_area + mem);
    out.solid = out.n_capped > 0 && out.n_simple == out.n_capped && out.n_open == 0 && out.share >= p.shell_enclose;
    if (build)
        for (const PsmLoop& L : out.loops)
            if (L.simple && !L.blade.indices.empty())
                its_merge(out.blades, L.blade);
    out.build_s = psm_secs(t0);
    return out;
}

// The pieces of one pass, by either path, and what P0 measures on them.
struct PsmResult
{
    bool                  ok{ false };
    std::string           err;
    double                claim_s{ 0. }, cut_s{ 0. };
    std::vector<double>   r7h_secs;
    std::string           r7h_stats;
    PaintSplitMultiPieces m;
    std::vector<PsmCompPlan> plans;
    size_t                claims_reused{ 0 };
    std::vector<PaintSplitClaimStats> claim_stats; // R7h / C paths
};

PsmResult psm_cut(const indexed_triangle_set& mesh, const PaintSplitPart& part, const PaintSplitRegion& r, const std::vector<int>& comps,
                  const PsmMode& mode, const PsmParams& prm)
{
    PsmResult out;
    std::vector<std::shared_ptr<const PaintSplitClaim>> claims;
    const auto t0 = PsmClock::now();
    if (mode.membrane) {
        for (size_t k = 0; k < comps.size(); ++k) {
            const PaintSplitSkinParams pk = paint_split_pass_params(mode.p, comps, k);
            out.plans.push_back(psm_plan(r, comps[k], pk, prm, true));
            if (out.plans.back().blades.indices.empty()) {
                out.err = "component " + std::to_string(comps[k]) + ": no membrane (no simple capped loop)";
                return out;
            }
            auto c        = std::make_shared<PaintSplitClaim>();
            c->mesh       = out.plans.back().blades;
            c->complement = true; // piece = part - blades (decomposed; the components carrying the selection)
            c->key        = paint_split_claim_key(part, r, comps[k], pk);
            claims.push_back(c);
        }
    } else {
        claims = paint_split_builtin_claims(part, r, comps, mode.p, &out.r7h_secs);
        std::ostringstream os;
        for (size_t k = 0; k < claims.size(); ++k) {
            const PaintSplitClaimStats& st = claims[k]->stats;
            out.claim_stats.push_back(st);
            os << " claim " << k << ": setup " << st.setup_s << " field " << st.field_s << " mesh " << st.mesh_s << " smooth " << st.smooth_s
               << " walls " << st.shell_wall_s << " s, cores " << st.shell_cores << " filled " << st.shell_cores_filled << " caps "
               << st.shell_caps << " key loops " << st.shell_key_loops << " real joins " << st.shell_real_joins << " fill joins "
               << st.shell_fill_joins << (st.shell_key_fallback ? " KEY FALLBACK" : "") << ";";
            if (mode.capc)
                os << " membrane caps " << st.membrane_caps << ", R7h caps kept " << st.membrane_refused << ", membrane " << st.membrane_s << " s"
                   << st.membrane_log;
        }
        out.r7h_stats = os.str();
    }
    out.claim_s   = psm_secs(t0);
    const auto t1 = PsmClock::now();
    out.m         = paint_split_assign_nearest_multi(mesh, r, comps, mode.p, claims);
    out.cut_s     = psm_secs(t1);
    out.claims_reused = size_t(out.m.claims_reused);
    if (!out.m.ok()) {
        out.err = std::string("cut failed: ") + paint_split_error_message(out.m.error);
        return out;
    }
    out.ok = true;
    return out;
}

// What both paths are measured by.
struct PsmMetrics
{
    double on_s{ 0. }, on_u{ 0. }, area_s{ 0. };          // piece skin on the selection / on the rest (mm2), selected area
    double on_s_band{ 0. }, on_u_band{ 0. }, area_s_band{ 0. }; // the same outside the 0.6 mm stair band
    PsmCutStats cut;                                      // the piece's cut faces
    double seam_max{ 0. }, seam_p95{ 0. };                // the cut faces' boundary from the paint line
    size_t piece_open{ 0 }, piece_many{ 0 }, body_open{ 0 }, body_many{ 0 }, piece_shells{ 0 };
    std::vector<int> parts;                               // per loop of the first component: 1 parted, 0 not, -1 not measured
    std::vector<double> part_sel, part_uns;               // per loop: share of the near selected skin on the piece, of the near rest skin on it
    indexed_triangle_set cut_faces;
};

PsmMetrics psm_measure(const PaintSplitRegion& r, const std::vector<int>& comps, const PaintSplitMultiPieces& m, const AABBMesh& part_tree)
{
    PsmMetrics out;
    indexed_triangle_set S, U;
    S.vertices = U.vertices = r.surface.vertices;
    for (size_t f = 0; f < r.surface.indices.size(); ++f) {
        const bool sel = r.facet_comp[f] >= 0 && std::find(comps.begin(), comps.end(), r.facet_comp[f]) != comps.end();
        (sel ? S : U).indices.push_back(r.surface.indices[f]);
    }
    const AABBMesh ts(S), tu(U);
    // The paint line, sampled every 0.1 mm into a 1 mm grid, per loop id.
    std::vector<std::vector<Vec3d>> lines;
    for (int c : comps)
        for (const PaintSplitLoop& loop : r.loops[size_t(c)]) {
            std::vector<Vec3d> l;
            for (const DrawCutSample& q : loop.pts)
                l.push_back(q.pos);
            lines.push_back(std::move(l));
        }
    std::unordered_map<int64_t, std::vector<std::pair<Vec3d, int>>> grid;
    auto gkey = [](int i, int j, int k) { return (int64_t(i + 100000) * 200003 + int64_t(j + 100000)) * 200003 + int64_t(k + 100000); };
    for (size_t li = 0; li < lines.size(); ++li) {
        const std::vector<Vec3d>& l = lines[li];
        for (size_t k = 0; k < l.size(); ++k) {
            const Vec3d a = l[k], b = l[(k + 1) % l.size()];
            const int   ns = std::max(1, int(std::ceil((b - a).norm() / 0.1)));
            for (int j = 0; j < ns; ++j) {
                const Vec3d p = a + (b - a) * (double(j) / ns);
                grid[gkey(int(std::floor(p.x())), int(std::floor(p.y())), int(std::floor(p.z())))].emplace_back(p, int(li));
            }
        }
    }
    auto loop_dist = [&](const Vec3d& p, int* which) {
        double    best = 1e9;
        const int i0 = int(std::floor(p.x())), j0 = int(std::floor(p.y())), k0 = int(std::floor(p.z()));
        for (int di = -3; di <= 3; ++di)
            for (int dj = -3; dj <= 3; ++dj)
                for (int dk = -3; dk <= 3; ++dk) {
                    auto it = grid.find(gkey(i0 + di, j0 + dj, k0 + dk));
                    if (it != grid.end())
                        for (const auto& [q, li] : it->second) {
                            const double d = (q - p).norm();
                            if (d < best) {
                                best = d;
                                if (which != nullptr)
                                    *which = li;
                            }
                        }
                }
        return best;
    };
    const double band = 0.6;
    for (size_t f = 0; f < S.indices.size(); ++f) {
        const double a = psm_tri_area(S, f);
        out.area_s += a;
        if (loop_dist(psm_tri_c(S, f), nullptr) > band)
            out.area_s_band += a;
    }
    if (m.pieces.empty())
        return out;
    const indexed_triangle_set& pc = m.pieces[0];
    for (const indexed_triangle_set& p : m.pieces)
        out.piece_shells += its_split(p).size();
    for (size_t f = 0; f < pc.indices.size(); ++f) {
        const double a = psm_tri_area(pc, f);
        const Vec3d  g = psm_tri_c(pc, f);
        const bool   src = !m.pieces_from_source.empty() && f < m.pieces_from_source[0].size() ? m.pieces_from_source[0][f] != 0 :
                                                                                                part_tree.squared_distance(g) < 1e-8;
        if (src) {
            const bool on_sel = ts.squared_distance(g) <= tu.squared_distance(g);
            (on_sel ? out.on_s : out.on_u) += a;
            if (loop_dist(g, nullptr) > band)
                (on_sel ? out.on_s_band : out.on_u_band) += a;
        } else
            out.cut_faces.indices.push_back(pc.indices[f]);
    }
    out.cut_faces.vertices = pc.vertices;
    out.cut               = psm_cut_stats(out.cut_faces);
    // The cut faces' boundary (where they meet the skin) against the paint line.
    {
        std::map<std::pair<int, int>, int> use;
        for (const Vec3i32& t : out.cut_faces.indices)
            for (int k = 0; k < 3; ++k)
                ++use[{ std::min(t[k], t[(k + 1) % 3]), std::max(t[k], t[(k + 1) % 3]) }];
        std::set<int> bv;
        for (const auto& [e, n] : use)
            if (n == 1)
                bv.insert(e.first), bv.insert(e.second);
        std::vector<double> d;
        for (int v : bv)
            d.push_back(loop_dist(pc.vertices[size_t(v)].cast<double>(), nullptr));
        std::sort(d.begin(), d.end());
        if (!d.empty())
            out.seam_max = d.back(), out.seam_p95 = d[size_t(0.95 * double(d.size() - 1))];
    }
    const auto po = psm_open_edges(pc), bo = psm_open_edges(m.body);
    out.piece_open = po.first, out.piece_many = po.second, out.body_open = bo.first, out.body_many = bo.second;
    // Per loop: the skin 1-2.5 mm from the loop on either side, on the piece or not.
    const AABBMesh pt(pc);
    std::vector<double> ns(lines.size(), 0.), np(lines.size(), 0.), us(lines.size(), 0.), up(lines.size(), 0.);
    for (size_t f = 0; f < r.surface.indices.size(); ++f) {
        const Vec3d g  = psm_tri_c(r.surface, f);
        int         li = -1;
        const double d = loop_dist(g, &li);
        if (li < 0 || d < 1.0 || d > 2.5)
            continue;
        const double a      = psm_tri_area(r.surface, f);
        const bool   sel    = r.facet_comp[f] >= 0 && std::find(comps.begin(), comps.end(), r.facet_comp[f]) != comps.end();
        const bool   on_pc  = pt.squared_distance(g) <= 1e-6;
        (sel ? ns : us)[size_t(li)] += a;
        if (on_pc)
            (sel ? np : up)[size_t(li)] += a;
    }
    for (size_t li = 0; li < lines.size(); ++li) {
        out.part_sel.push_back(ns[li] > 0. ? np[li] / ns[li] : -1.);
        out.part_uns.push_back(us[li] > 0. ? up[li] / us[li] : -1.);
        out.parts.push_back(ns[li] > 0. && us[li] > 0. ? (np[li] >= 0.95 * ns[li] && up[li] <= 0.05 * us[li] ? 1 : 0) : -1);
    }
    return out;
}

std::string psm_report(const PsmMode& mode, const PsmResult& res, const PsmMetrics& mt)
{
    std::ostringstream os;
    os.setf(std::ios::fixed);
    os.precision(3);
    os << "  " << mode.name << (mode.membrane ? " [membrane]" : mode.capc ? " [C: R7h walls + membrane cap]" : " [R7h]") << ": claim " << res.claim_s << " s + cut " << res.cut_s << " s = Apply "
       << res.claim_s + res.cut_s << " s (one-pass: repair " << res.m.total.repair << ", booleans+exports " << res.m.total.cut << "); reused "
       << res.claims_reused << res.r7h_stats;
    if (!res.ok) {
        os << "\n    FAILED: " << res.err;
        return os.str();
    }
    os.precision(1);
    os << "\n    volumes: piece " << res.m.piece_volume[0] << " body " << res.m.body_volume << " loose " << res.m.loose_volume << " ("
       << res.m.loose.size() << " piece(s)), source " << res.m.source_volume << ", conservation "
       << (res.m.piece_volume[0] + res.m.body_volume + res.m.loose_volume - res.m.source_volume) << " mm3";
    os.precision(3);
    os << "\n    skin: piece on selection " << 100. * mt.on_s / std::max(1e-9, mt.area_s) << " %, on rest " << mt.on_u << " mm2; outside the 0.6 mm band "
       << 100. * mt.on_s_band / std::max(1e-9, mt.area_s_band) << " % / " << mt.on_u_band << " mm2";
    os << "\n    cut faces " << mt.cut.area << " mm2 in " << mt.cut.comps << " piece(s); crumbs " << mt.cut.small_comps << " = " << mt.cut.small_area
       << " mm2 = " << 100. * mt.cut.small_area / std::max(1e-9, mt.cut.area) << " %";
    os << "\n    seam (cut-face boundary) from the paint line: max " << mt.seam_max << " p95 " << mt.seam_p95 << " mm";
    os << "\n    watertight: piece open " << mt.piece_open << " non-manifold " << mt.piece_many << ", body open " << mt.body_open << " non-manifold "
       << mt.body_many << "; piece shells " << mt.piece_shells;
    os << "\n    parts per loop:";
    for (size_t i = 0; i < mt.parts.size(); ++i)
        os << " [" << i << ": " << (mt.parts[i] < 0 ? "n/a" : mt.parts[i] ? "parted" : "NOT parted") << ", sel on piece " << mt.part_sel[i]
           << ", rest on piece " << mt.part_uns[i] << "]";
    return os.str();
}

std::string psm_plan_report(const PsmCompPlan& pl)
{
    std::ostringstream os;
    os.setf(std::ios::fixed);
    os.precision(3);
    os << "  component " << pl.comp << ": selected " << pl.sel_area << " mm2, loops " << pl.loops.size() << " (capped " << pl.n_capped << ", island "
       << pl.n_island << ", open " << pl.n_open << "), simple " << pl.n_simple << "/" << pl.n_capped << ", share " << pl.share << " -> "
       << (pl.solid ? "SOLID (membrane path)" : "skin (today's path)") << ", membranes built in " << pl.build_s << " s";
    for (size_t i = 0; i < pl.loops.size(); ++i) {
        const PsmLoop& L = pl.loops[i];
        os << "\n    loop " << i << ": " << psm_kind_name(L.cls.kind) << " (ratio " << L.cls.ratio << ", outside " << L.cls.outside_share << "), "
           << L.cls.line.size() << " samples";
        if (L.cls.kind != PsmKind::Capped)
            continue;
        os << "; plane " << L.plane << (L.simple ? "" : " NOT SIMPLE (" + L.fail + ")") << ", best fit: " << L.crossings << " crossing(s), tangent >= "
           << L.edge_on_deg << " deg off n; seam dev max " << L.seam_dev_max << " p95 " << L.seam_dev_p95 << ", stairs " << L.stair_max << " mm";
        if (L.simple)
            os << "; area " << L.proj_area << " mm2, c " << L.c.transpose() << ", n " << L.n.transpose() << ", key " << L.h_min << ".." << L.h_max
               << " mm; blade " << L.blade.indices.size() << " tris, vol " << L.blade_volume << ", open " << L.open_e << " nm " << L.many_e
               << (L.selfx_checked ? (L.selfx ? ", SELF-INTERSECTS" : ", no self-intersection") : "") << ", " << L.build_s << " s";
    }
    return os.str();
}

void psm_dump(const std::string& base, const PsmResult& res, const PsmMetrics& mt)
{
    if (res.m.pieces.empty())
        return;
    psm_dump_obj(base + "_piece0.obj", res.m.pieces[0]);
    psm_dump_obj(base + "_cut0.obj", mt.cut_faces);
    BoundingBoxf3 pb;
    for (const Vec3f& v : res.m.pieces[0].vertices)
        pb.merge(v.cast<double>());
    pb.min -= Vec3d::Constant(8.), pb.max += Vec3d::Constant(8.);
    indexed_triangle_set bc;
    std::vector<int>     remap(res.m.body.vertices.size(), -1);
    for (const Vec3i32& t : res.m.body.indices) {
        bool in = false;
        for (int k = 0; k < 3; ++k)
            in |= pb.contains(res.m.body.vertices[t[k]].cast<double>());
        if (!in)
            continue;
        Vec3i32 nt;
        for (int k = 0; k < 3; ++k) {
            int& rr = remap[size_t(t[k])];
            if (rr < 0)
                rr = int(bc.vertices.size()), bc.vertices.push_back(res.m.body.vertices[t[k]]);
            nt[k] = rr;
        }
        bc.indices.push_back(nt);
    }
    psm_dump_obj(base + "_body.obj", bc);
    for (const PsmCompPlan& pl : res.plans)
        for (size_t i = 0; i < pl.loops.size(); ++i) {
            const PsmLoop& L = pl.loops[i];
            if (!L.blade.indices.empty())
                psm_dump_obj(base + "_c" + std::to_string(pl.comp) + "_blade" + std::to_string(i) + ".obj", L.blade);
            if (!L.seam.empty())
                psm_dump_line(base + "_c" + std::to_string(pl.comp) + "_seam" + std::to_string(i) + ".obj", L.seam);
        }
}

} // namespace

// ------------------------------------------------------------------------------------------------ the Grinch
TEST_CASE("Paint split membrane P0: the owner's figure, every patch's loops and patch 7 cut both ways", "[.][PaintSplitMembraneP0]")
{
    const char* path = std::getenv("PAINT_SPLIT_GRINCH");
    const char* dump = std::getenv("PSM_DUMP");
    if (path == nullptr || *path == 0) {
        WARN("PAINT_SPLIT_GRINCH not set");
        return;
    }
    const PsmParams                prm       = PsmParams::from_env();
    const std::vector<std::string> picks     = psm_list("PSM_PICK", "7");
    const std::vector<std::string> modes     = psm_list("PSM_MODES", "m2_0,m2_20,m2_20o,m2_20k6,m2_20ok6,s2_0,s2_20,s2_20o,s2_20k6,s2_20ok6");
    const std::vector<std::string> gate_mode = psm_list("PSM_GATE_MODE", "m2_20k6");
    const bool                     run_r7h   = psm_env("PSM_R7H", 1.) != 0.;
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
    const auto           tp   = PsmClock::now();
    const PaintSplitPart part = paint_split_prepare_part(tm.its);
    REQUIRE(part.ok);
    const AABBMesh part_tree(part.mesh);
    WARN("Grinch: " << tm.its.indices.size() << " facets, prepared in " << psm_secs(tp) << " s");
    TriangleSelector sel(tm);
    sel.deserialize(paint, true);
    std::vector<char> covered(tm.its.indices.size(), 0);
    int               n = 0;
    // Gate tallies over every patch.
    size_t g_capped = 0, g_simple = 0, g_blades_eval = 0, g_blades_parted = 0, g_selfx = 0, g_open_blades = 0;
    std::ostringstream gate_rows;
    for (size_t st = 1; st < paint.used_states.size(); ++st) {
        if (!paint.used_states[st])
            continue;
        std::vector<int>           src;
        const indexed_triangle_set leaves = sel.get_facets_strict(EnforcerBlockerType(st), &src);
        for (size_t i = 0; i < leaves.indices.size(); ++i) {
            if (src[i] < 0 || covered[size_t(src[i])])
                continue;
            const Vec3i32& t    = leaves.indices[i];
            const Vec3f    hit  = (leaves.vertices[t[0]] + leaves.vertices[t[1]] + leaves.vertices[t[2]]) / 3.f;
            const auto     mask = paint_split_pick(tm, paint, TriangleSelector::TriangleSplittingData(), src[i], hit, false);
            {
                TriangleSelector mk(tm);
                mk.deserialize(mask, true);
                std::vector<int> msrc;
                mk.get_facets_strict(EnforcerBlockerType::ENFORCER, &msrc);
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
            const std::vector<int> comps = paint_split_pass_components(r);
            // ---- Gate: every patch, the gate mode, membranes and the parting test.
            PsmMode gm;
            REQUIRE(psm_parse_mode(gate_mode.front(), gm));
            std::ostringstream os;
            os << "patch " << n << " (state " << st << "): " << r.num_components() << " component(s), " << comps.size() << " OK";
            bool all_solid = !comps.empty();
            std::vector<PsmCompPlan> plans;
            for (size_t k = 0; k < comps.size(); ++k) {
                plans.push_back(psm_plan(r, comps[k], paint_split_pass_params(gm.p, comps, k), prm, false));
                const PsmCompPlan& pl = plans.back();
                os << "\n" << psm_plan_report(pl);
                g_capped += pl.n_capped, g_simple += pl.n_simple;
                for (const PsmLoop& L : pl.loops)
                    g_selfx += L.selfx_checked && L.selfx;
                all_solid &= pl.solid;
            }
            // Parting: only where every component would take the membrane path (open loops are not cut by blades).
            if (all_solid) {
                const PsmResult  res = psm_cut(tm.its, part, r, comps, gm, prm);
                const PsmMetrics mt  = res.ok ? psm_measure(r, comps, res.m, part_tree) : PsmMetrics();
                os << "\n" << psm_report(gm, res, mt);
                // Loop order in the metrics = comps' loops in order; only capped loops are blades.
                size_t li = 0;
                for (const PsmCompPlan& pl : plans)
                    for (const PsmLoop& L : pl.loops) {
                        if (L.simple) {
                            ++g_blades_eval;
                            if (res.ok && li < mt.parts.size() && mt.parts[li] == 1)
                                ++g_blades_parted;
                        }
                        ++li;
                    }
            } else
                for (const PsmCompPlan& pl : plans)
                    g_open_blades += pl.n_simple;
            WARN(os.str());
            gate_rows << "patch " << n << ": " << (all_solid ? "solid" : "skin") << "\n";
            if (std::find(picks.begin(), picks.end(), std::to_string(n)) == picks.end())
                continue;
            // ---- Full measurement of the picked patch, both paths.
            for (const std::string& ms : modes) {
                PsmMode md;
                if (!psm_parse_mode(ms, md) || (!md.membrane && !run_r7h))
                    continue;
                const PsmResult  res = psm_cut(tm.its, part, r, comps, md, prm);
                const PsmMetrics mt  = res.ok ? psm_measure(r, comps, res.m, part_tree) : PsmMetrics();
                std::ostringstream ps;
                ps << "patch " << n << "\n" << psm_report(md, res, mt);
                if (md.membrane)
                    for (const PsmCompPlan& pl : res.plans)
                        ps << "\n" << psm_plan_report(pl);
                WARN(ps.str());
                if (dump != nullptr && *dump != 0)
                    psm_dump(std::string(dump) + "/p" + std::to_string(n) + "_" + ms, res, mt);
            }
            if (dump != nullptr && *dump != 0) {
                indexed_triangle_set S;
                S.vertices = r.surface.vertices;
                for (size_t f = 0; f < r.surface.indices.size(); ++f)
                    if (r.facet_comp[f] >= 0 && std::find(comps.begin(), comps.end(), r.facet_comp[f]) != comps.end())
                        S.indices.push_back(r.surface.indices[f]);
                psm_dump_obj(std::string(dump) + "/p" + std::to_string(n) + "_paint.obj", S);
            }
        }
    }
    WARN("P0 GATE (mode " << gate_mode.front() << "): capped loops " << g_capped << ", project simply " << g_simple << " ("
                          << (g_capped ? 100. * double(g_simple) / double(g_capped) : 0.) << " %); blades on solid regions " << g_blades_eval
                          << ", parted " << g_blades_parted << "; blades on skin regions (not cut) " << g_open_blades << "; self-intersecting blades "
                          << g_selfx << "\n" << gate_rows.str());
}

// ------------------------------------------------------------------------------------------------ the cylinder
// The R7h test's cylinder (r 8, z 0..40, painted above z 20): lean at 1 and 3 mm from the seam (x = 7 and 5), the top,
// the wedge against section 5's formula, both paths.
TEST_CASE("Paint split membrane P0: the painted cylinder, both paths", "[.][PaintSplitMembraneCyl]")
{
    const PsmParams prm  = PsmParams::from_env();
    const char*     dump = std::getenv("PSM_DUMP");
    const int       segs = 128;
    indexed_triangle_set cyl;
    {
        const int rings = 81;
        for (int j = 0; j < rings; ++j)
            for (int i = 0; i < segs; ++i) {
                const double a = 2. * PSM_PI * double(i) / double(segs);
                cyl.vertices.emplace_back(float(8. * std::cos(a)), float(8. * std::sin(a)), float(0.5 * double(j)));
            }
        const int bottom = int(cyl.vertices.size()), top = bottom + 1;
        cyl.vertices.emplace_back(0.f, 0.f, 0.f);
        cyl.vertices.emplace_back(0.f, 0.f, 40.f);
        auto id = [segs](int i, int j) { return j * segs + (i % segs); };
        for (int j = 0; j + 1 < rings; ++j)
            for (int i = 0; i < segs; ++i) {
                cyl.indices.emplace_back(id(i, j), id(i + 1, j), id(i + 1, j + 1));
                cyl.indices.emplace_back(id(i, j), id(i + 1, j + 1), id(i, j + 1));
            }
        for (int i = 0; i < segs; ++i) {
            cyl.indices.emplace_back(bottom, id(i + 1, 0), id(i, 0));
            cyl.indices.emplace_back(top, id(i, rings - 1), id(i + 1, rings - 1));
        }
    }
    TriangleMesh     tmc(cyl);
    TriangleSelector selc(tmc);
    for (int i = 0; i < int(cyl.indices.size()); ++i)
        if (psm_tri_c(cyl, size_t(i)).z() > 20.)
            selc.set_facet(i, EnforcerBlockerType::ENFORCER);
    const PaintSplitRegion r = paint_split_region(cyl, selc.serialize());
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() == 1);
    const PaintSplitPart part = paint_split_prepare_part(cyl);
    REQUIRE(part.ok);
    const AABBMesh part_tree(part.mesh);
    auto lowest = [](const indexed_triangle_set& its, double x, double y) {
        double z = 1e9;
        for (const Vec3i32& t : its.indices) {
            const Vec3d  a = its.vertices[t[0]].cast<double>(), b = its.vertices[t[1]].cast<double>(), c = its.vertices[t[2]].cast<double>();
            const double den = (b.y() - c.y()) * (a.x() - c.x()) + (c.x() - b.x()) * (a.y() - c.y());
            if (std::abs(den) < 1e-12)
                continue;
            const double l0 = ((b.y() - c.y()) * (x - c.x()) + (c.x() - b.x()) * (y - c.y())) / den;
            const double l1 = ((c.y() - a.y()) * (x - c.x()) + (a.x() - c.x()) * (y - c.y())) / den;
            const double l2 = 1. - l0 - l1;
            if (l0 < 0. || l1 < 0. || l2 < 0.)
                continue;
            z = std::min(z, l0 * a.z() + l1 * b.z() + l2 * c.z());
        }
        return z;
    };
    const std::vector<std::string> modes = psm_list("PSM_CYL_MODES", "m2_0,m2_20,m2_20o,m2_20k6,m2_20ok6,s2_0,s2_20,s2_20o,s2_20k6,s2_20ok6,c2_0,c2_20,"
                                                                     "c2_20o,c2_20k6,c2_20ok6");
    const double limb = PSM_PI * 64. * 20.;
    for (const std::string& ms : modes) {
        PsmMode md;
        if (!psm_parse_mode(ms, md))
            continue;
        if (md.capc && dump != nullptr && *dump != 0)
            md.p.membrane.dump = std::string(dump) + "/cyl_" + ms + "_";
        const PsmResult  res = psm_cut(cyl, part, r, { 0 }, md, prm);
        const PsmMetrics mt  = res.ok ? psm_measure(r, { 0 }, res.m, part_tree) : PsmMetrics();
        std::ostringstream os;
        os << "cylinder\n" << psm_report(md, res, mt);
        for (const PsmCompPlan& pl : res.plans)
            os << "\n" << psm_plan_report(pl);
        if (res.ok) {
            const double th = paint_split_taper_angle(md.p.taper_pct), tn = std::tan(th);
            const double K  = md.p.key_depth > 0. ? md.p.key_depth : 8.;
            const double wedge = PSM_PI * tn * (64. * K - 8. * K * K + K * K * K / 3.);
            const double s     = md.p.taper_out ? -1. : 1.;
            // The piece's lowest point (In) or the body's highest (Out) at 1 and 3 mm in from the skin.
            const indexed_triangle_set& pc = res.m.pieces[0];
            const double z1 = lowest(pc, 7., 0.), z3 = lowest(pc, 5., 0.), za = lowest(pc, 0.01, 0.01);
            os.setf(std::ios::fixed);
            os.precision(3);
            os << "\n    design " << th * 180. / PSM_PI << " deg; lean at 1 mm " << std::atan2(s * (z1 - 20.), 1.) * 180. / PSM_PI << " deg, at 3 mm "
               << std::atan2(s * (z3 - 20.) / 3., 1.) * 180. / PSM_PI << " deg (z " << z1 << ", " << z3 << "); axis z " << za << " (design "
               << 20. + s * K * tn << "); piece " << res.m.piece_volume[0] << " vs straight " << limb << " -/+ wedge " << wedge << " = "
               << limb - s * wedge << " (" << 100. * (res.m.piece_volume[0] - (limb - s * wedge)) / std::max(1e-9, wedge) << " % of the wedge)";
        }
        WARN(os.str());
        if (dump != nullptr && *dump != 0)
            psm_dump(std::string(dump) + "/cyl_" + ms, res, mt);
    }
}

// ------------------------------------------------------------------------------------------------ option C on the Grinch
// Option C (design section 15): R7h's walls with the membrane as the cap (engine flag PaintSplitSkinParams::membrane). Every
// patch is cut by the gate modes (PSC_GATE, default c2_20k6 and s2_20k6: C against R7h) and measured the same way; the
// picked patches (PSM_PICK) by every mode of PSM_MODES, dumped under PSM_DUMP (pieces, cut faces, and the engine's feet,
// rims, caps and blades).
TEST_CASE("Paint split membrane option C: the owner's figure, R7h walls with the membrane cap", "[.][PaintSplitMembraneC]")
{
    const char* path = std::getenv("PAINT_SPLIT_GRINCH");
    const char* dump = std::getenv("PSM_DUMP");
    if (path == nullptr || *path == 0) {
        WARN("PAINT_SPLIT_GRINCH not set");
        return;
    }
    const PsmParams                prm     = PsmParams::from_env();
    const std::vector<std::string> picks   = psm_list("PSM_PICK", "7");
    const std::vector<std::string> modes   = psm_list("PSM_MODES", "c2_0,c2_20,c2_20o,c2_20k6,c2_20ok6,s2_0,s2_20,s2_20o,s2_20k6,s2_20ok6");
    const std::vector<std::string> gates   = psm_list("PSC_GATE", "c2_20k6,s2_20k6");
    const std::vector<std::string> patches = psm_list("PSC_PATCHES", "");
    const bool                     dumping = dump != nullptr && *dump != 0;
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
    const PaintSplitPart part = paint_split_prepare_part(tm.its);
    REQUIRE(part.ok);
    const AABBMesh   part_tree(part.mesh);
    TriangleSelector sel(tm);
    sel.deserialize(paint, true);
    std::vector<char> covered(tm.its.indices.size(), 0);
    int               n = 0;
    struct Tally
    {
        size_t loops{ 0 }, parted{ 0 }, patches{ 0 }, patches_parted{ 0 }, fallbacks{ 0 }, fill{ 0 }, real{ 0 }, caps{ 0 }, refused{ 0 }, failed{ 0 };
        double apply{ 0. };
    };
    std::map<std::string, Tally> tally;
    std::ostringstream           rows;
    for (size_t st = 1; st < paint.used_states.size(); ++st) {
        if (!paint.used_states[st])
            continue;
        std::vector<int>           src;
        const indexed_triangle_set leaves = sel.get_facets_strict(EnforcerBlockerType(st), &src);
        for (size_t i = 0; i < leaves.indices.size(); ++i) {
            if (src[i] < 0 || covered[size_t(src[i])])
                continue;
            const Vec3i32& t    = leaves.indices[i];
            const Vec3f    hit  = (leaves.vertices[t[0]] + leaves.vertices[t[1]] + leaves.vertices[t[2]]) / 3.f;
            const auto     mask = paint_split_pick(tm, paint, TriangleSelector::TriangleSplittingData(), src[i], hit, false);
            {
                TriangleSelector mk(tm);
                mk.deserialize(mask, true);
                std::vector<int> msrc;
                mk.get_facets_strict(EnforcerBlockerType::ENFORCER, &msrc);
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
            const std::string      ns    = std::to_string(n);
            const std::vector<int> comps = paint_split_pass_components(r);
            const bool             gate_this = patches.empty() || std::find(patches.begin(), patches.end(), ns) != patches.end();
            const bool             picked    = std::find(picks.begin(), picks.end(), ns) != picks.end();
            if (!gate_this && !picked)
                continue;
            rows << "patch " << n << ":";
            for (const std::string& gm_name : gate_this ? gates : std::vector<std::string>()) {
                PsmMode gm;
                if (!psm_parse_mode(gm_name, gm))
                    continue;
                const PsmResult  res = psm_cut(tm.its, part, r, comps, gm, prm);
                const PsmMetrics mt  = res.ok ? psm_measure(r, comps, res.m, part_tree) : PsmMetrics();
                WARN("GATE patch " << n << " (state " << st << ")\n" << psm_report(gm, res, mt));
                Tally& T = tally[gm_name];
                ++T.patches;
                T.apply += res.claim_s + res.cut_s;
                size_t lp = 0, lm = 0;
                for (int p : mt.parts)
                    lm += p >= 0, lp += p == 1;
                T.loops += lm, T.parted += lp;
                T.patches_parted += res.ok && lm > 0 && lp == lm;
                T.failed += !res.ok;
                for (const auto& c : res.claim_stats) {
                    T.fallbacks += c.shell_key_fallback;
                    T.fill += c.shell_fill_joins, T.real += c.shell_real_joins, T.caps += c.membrane_caps, T.refused += c.membrane_refused;
                }
                rows << " " << gm_name << " " << lp << "/" << lm << " parted" << (res.ok ? "" : " FAILED");
            }
            rows << "\n";
            if (!picked)
                continue;
            for (const std::string& ms : modes) {
                PsmMode md;
                if (!psm_parse_mode(ms, md))
                    continue;
                const std::string base = dumping ? std::string(dump) + "/p" + ns + "_" + ms : std::string();
                if (md.capc && dumping)
                    md.p.membrane.dump = base + "_";
                const PsmResult  res = psm_cut(tm.its, part, r, comps, md, prm);
                const PsmMetrics mt  = res.ok ? psm_measure(r, comps, res.m, part_tree) : PsmMetrics();
                WARN("patch " << n << "\n" << psm_report(md, res, mt));
                if (dumping)
                    psm_dump(base, res, mt);
            }
            if (dumping) {
                indexed_triangle_set S;
                S.vertices = r.surface.vertices;
                for (size_t f = 0; f < r.surface.indices.size(); ++f)
                    if (r.facet_comp[f] >= 0 && std::find(comps.begin(), comps.end(), r.facet_comp[f]) != comps.end())
                        S.indices.push_back(r.surface.indices[f]);
                psm_dump_obj(std::string(dump) + "/p" + ns + "_paint.obj", S);
            }
        }
    }
    std::ostringstream os;
    os.setf(std::ios::fixed);
    os.precision(1);
    os << "OPTION C GATE\n" << rows.str();
    for (const auto& [name, T] : tally)
        os << name << ": patches " << T.patches << " (all loops parted on " << T.patches_parted << ", failed " << T.failed << "), loops parted "
           << T.parted << "/" << T.loops << ", Key fallbacks " << T.fallbacks << ", real joins " << T.real << ", fill joins " << T.fill
           << ", membrane caps " << T.caps << ", R7h caps kept " << T.refused << ", Apply total " << T.apply << " s\n";
    WARN(os.str());
}
