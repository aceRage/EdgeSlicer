// Paint Split R1 (tests/design_paint_split.md section 8): the nearest-skin claim, evaluated sparsely.
//
// The cut is unchanged: the piece is the material nearer to the region's selected skin S than to the rest of
// the part's skin U, limited by Depth and by the reach. What changes is how its surface is found:
//   E1  a coarse-to-fine sparse field. The field g is 2-Lipschitz, so a cell whose centre value exceeds
//       2 x its half-diagonal holds no zero and is never refined. Only cells near the surface are sampled.
//   S1  exact edge roots: a consistent tetrahedral split of every cell (Kuhn), each crossing found on the exact
//       field by regula falsi. The result is a closed 2-manifold by construction.
//   D23 near the skin (within a voxel, then half a voxel) the claim's edges are split and the new vertices put on the exact
//       zero set, three times by default: a finer voxel where the cut meets the paint line.
//   S2  pinned Taubin smoothing of the claim (the cutter, so both halves still mate). Triangles within 1.5
//       voxels of the part's skin do not move, so the seam stays on the paint line.
// The claim is also clipped a little outside the part (it is intersected with the part anyway), and when the
// selected skin is the larger side the complement is meshed instead: the claim's outside shell then wraps the
// smaller skin.
#include "PaintSplit.hpp"
#include "PaintSplitInternal.hpp"
#include "AABBMesh.hpp"
#include "MeshRepair.hpp"
#include "TriangleMesh.hpp"
#include "ColorSplitInternal.hpp"
#include "ClipperUtils.hpp"
#include "Triangulation.hpp"

#include <manifold/manifold.h>

#include <Eigen/Cholesky>
#include <Eigen/Eigenvalues>
#include <Eigen/Sparse>

#include <tbb/blocked_range.h>
#include <tbb/enumerable_thread_specific.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_sort.h>

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <numeric>
#include <stdexcept>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace Slic3r {

// ----------------------------------------------------------------------------------------- inside / outside

// Definitely outside the part: a coarse grid over the part's box, flooded from its border through the cells the
// skin does not reach (6-connected). A closed skin cannot be crossed that way, whatever its shells do inside
// (overlapping shells, fan-filled holes), so a flooded cell is outside for sure. A cell the flood misses may still
// be outside: the claim is just not clipped there. (Pseudo-normal signs were tried first and flip on overlapping
// shells, which carved holes in the claim.)
class PaintSplitOutside
{
public:
    PaintSplitOutside(const indexed_triangle_set& mesh, double margin)
    {
        BoundingBoxf3 mb;
        for (const Vec3f& v : mesh.vertices)
            mb.merge(v.cast<double>());
        const Vec3d size = mb.size() + Vec3d::Constant(2. * margin);
        m_c              = std::max(1.5, std::cbrt(std::max(1., size.x() * size.y() * size.z()) / 600000.));
        m_o              = mb.min - Vec3d::Constant(margin + m_c);
        for (int a = 0; a < 3; ++a)
            m_n[a] = int(std::ceil((size(a) + 2. * m_c) / m_c)) + 1;
        const size_t   total = size_t(m_n[0]) * size_t(m_n[1]) * size_t(m_n[2]);
        const AABBMesh tree(mesh);
        const double   lim = 0.5 * std::sqrt(3.) * m_c * 1.01 + 1e-6;
        std::vector<uint8_t> barrier(total, 0);
        tbb::parallel_for(tbb::blocked_range<int>(0, m_n[2]), [&](const tbb::blocked_range<int>& r) {
            for (int k = r.begin(); k < r.end(); ++k)
                for (int j = 0; j < m_n[1]; ++j)
                    for (int i = 0; i < m_n[0]; ++i)
                        barrier[idx(i, j, k)] = tree.squared_distance(m_o + m_c * Vec3d(i + 0.5, j + 0.5, k + 0.5)) <= lim * lim;
        });
        m_flood.assign(total, 0);
        std::vector<size_t> queue;
        auto push = [&](int i, int j, int k) {
            if (i < 0 || j < 0 || k < 0 || i >= m_n[0] || j >= m_n[1] || k >= m_n[2])
                return;
            const size_t c = idx(i, j, k);
            if (barrier[c] || m_flood[c])
                return;
            m_flood[c] = 1;
            queue.push_back(c);
        };
        for (int k = 0; k < m_n[2]; ++k)
            for (int j = 0; j < m_n[1]; ++j)
                for (int i = 0; i < m_n[0]; ++i)
                    if (i == 0 || j == 0 || k == 0 || i == m_n[0] - 1 || j == m_n[1] - 1 || k == m_n[2] - 1)
                        push(i, j, k);
        for (size_t q = 0; q < queue.size(); ++q) {
            const size_t c = queue[q];
            const int    i = int(c % size_t(m_n[0])), j = int((c / size_t(m_n[0])) % size_t(m_n[1])),
                      k = int(c / (size_t(m_n[0]) * size_t(m_n[1])));
            push(i - 1, j, k), push(i + 1, j, k), push(i, j - 1, k), push(i, j + 1, k), push(i, j, k - 1), push(i, j, k + 1);
        }
    }

    bool flooded(const Vec3d& p) const
    {
        const Vec3d q = (p - m_o) / m_c;
        const int   i = int(std::floor(q.x())), j = int(std::floor(q.y())), k = int(std::floor(q.z()));
        if (i < 0 || j < 0 || k < 0 || i >= m_n[0] || j >= m_n[1] || k >= m_n[2])
            return true;
        return m_flood[idx(i, j, k)] != 0;
    }

private:
    size_t idx(int i, int j, int k) const { return (size_t(k) * size_t(m_n[1]) + size_t(j)) * size_t(m_n[0]) + size_t(i); }

    double               m_c{ 1. };
    Vec3d                m_o{ Vec3d::Zero() };
    int                  m_n[3]{ 0, 0, 0 };
    std::vector<uint8_t> m_flood;
};

// The flood grids of a prepared part, one per margin (the margin follows the voxel size).
struct PaintSplitPart::Cache
{
    std::mutex                                                     mutex;
    std::vector<std::pair<double, std::shared_ptr<const PaintSplitOutside>>> grids;
};

namespace {

using PsClock = std::chrono::steady_clock;
double ps_secs_since(PsClock::time_point t0) { return std::chrono::duration<double>(PsClock::now() - t0).count(); }

// 64-bit FNV-1a over raw bytes.
uint64_t ps_hash_bytes(uint64_t h, const void* data, size_t n)
{
    const unsigned char* p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < n; ++i) {
        h ^= uint64_t(p[i]);
        h *= 1099511628211ull;
    }
    return h;
}
template<class T> uint64_t ps_hash_vec(uint64_t h, const std::vector<T>& v)
{
    const uint64_t n = v.size();
    h                = ps_hash_bytes(h, &n, sizeof(n));
    return v.empty() ? h : ps_hash_bytes(h, v.data(), v.size() * sizeof(T));
}
template<class T> uint64_t ps_hash_val(uint64_t h, const T& v) { return ps_hash_bytes(h, &v, sizeof(T)); }

std::shared_ptr<const PaintSplitOutside> ps_part_outside(const PaintSplitPart& part, double margin)
{
    if (!part.cache)
        return std::make_shared<PaintSplitOutside>(part.mesh, margin);
    std::lock_guard<std::mutex> lk(part.cache->mutex);
    for (const auto& [m, g] : part.cache->grids)
        if (m == margin)
            return g;
    auto g = std::make_shared<const PaintSplitOutside>(part.mesh, margin);
    part.cache->grids.emplace_back(margin, g);
    return g;
}

// ----------------------------------------------------------------------------------------- the field

// ----------------------------------------------------------------------------------------- R3: the normal-cone gate
//
// Design 8.4 G4: p is claimed only when it lies within a cone of half angle theta round the inward normal under its
// nearest selected skin point c. With the facet's own normal the gate can only act where c lies on the paint line:
// anywhere else on the selected skin p - c runs along the normal (or within the normal cone of an edge or a vertex),
// so the cone holds at any angle. With `cone_normal_mm` > 0 the normal is the selected skin's averaged over that
// radius, which leans away from a facet's own near a fused junction.
//
// The term k = min(cos(theta) |p - c| - d, d) - ramp, with d = (p - c).(-n_c), is positive (reject) only on the
// inner side of c (d > 0) and outside the cone; it is continuous in d, and points outside the part (d < 0) are never
// gated (the clip shell past the skin must stay).
struct PsCone
{
    bool   on{ false };
    double cos_t{ -1. };
    double ramp{ 0. };
    const indexed_triangle_set* S{ nullptr };
    std::vector<Vec3d>   fn;        // per S facet: unit outward normal
    std::vector<uint8_t> edge_line; // per S facet x 3: edge k (t[k] -> t[k+1]) lies on the paint line
    std::vector<uint8_t> vert_line; // per vertex (of region.surface): on the paint line
    std::vector<uint32_t> vstart, vfaces; // S facets per vertex
    std::vector<Vec3d>   vn;        // regional normals per vertex (cone_normal_mm > 0), else empty
    const AABBMesh*      te{ nullptr }; // the excluded components' skin: inside their territory nothing is gated

    // The gate term at p (nearest selected point c on S facet f, |p - c| = ds); false when p is not gated.
    bool term(const Vec3d& p, int f, const Vec3d& c, double ds, double& k) const
    {
        const Vec3i32& t = S->indices[size_t(f)];
        const Vec3d    d = p - c;
        double         dot;
        if (!vn.empty()) {
            // Regional normal, interpolated by c's barycentric coordinates.
            const Vec3d a = S->vertices[t[0]].cast<double>(), b = S->vertices[t[1]].cast<double>(), e = S->vertices[t[2]].cast<double>();
            const Vec3d v0 = b - a, v1 = e - a, v2 = c - a;
            const double d00 = v0.dot(v0), d01 = v0.dot(v1), d11 = v1.dot(v1), d20 = v2.dot(v0), d21 = v2.dot(v1);
            const double den = d00 * d11 - d01 * d01;
            Vec3d        n   = fn[size_t(f)];
            if (std::abs(den) > 1e-30) {
                const double w1 = (d11 * d20 - d01 * d21) / den, w2 = (d00 * d21 - d01 * d20) / den, w0 = 1. - w1 - w2;
                const Vec3d  m  = w0 * vn[size_t(t[0])] + w1 * vn[size_t(t[1])] + w2 * vn[size_t(t[2])];
                if (m.squaredNorm() > 1e-12)
                    n = m.normalized();
            }
            dot = -d.dot(n);
        } else {
            // The facet's own normal: only a paint-line edge or vertex can fail the cone.
            const double eps2 = 1e-8; // (1e-4 mm)
            int          vert = -1, edge = -1;
            for (int k = 0; k < 3 && vert < 0; ++k)
                if (vert_line[size_t(t[k])] && (S->vertices[t[k]].cast<double>() - c).squaredNorm() < eps2)
                    vert = t[k];
            if (vert < 0)
                for (int k = 0; k < 3 && edge < 0; ++k) {
                    if (!edge_line[3 * size_t(f) + size_t(k)])
                        continue;
                    const Vec3d  a = S->vertices[t[k]].cast<double>(), b = S->vertices[t[(k + 1) % 3]].cast<double>();
                    const Vec3d  ab = b - a;
                    const double s  = ab.squaredNorm() > 0. ? std::clamp((c - a).dot(ab) / ab.squaredNorm(), 0., 1.) : 0.;
                    if ((a + s * ab - c).squaredNorm() < eps2)
                        edge = k;
                }
            if (vert >= 0) {
                dot = -std::numeric_limits<double>::max();
                for (uint32_t i = vstart[size_t(vert)]; i < vstart[size_t(vert) + 1]; ++i)
                    dot = std::max(dot, -d.dot(fn[vfaces[i]]));
            } else if (edge >= 0)
                dot = -d.dot(fn[size_t(f)]);
            else
                return false;
        }
        k = std::min(cos_t * ds - dot, dot) - ramp;
        return true;
    }
};

PsCone ps_make_cone(const PaintSplitRegion& region, const indexed_triangle_set& S, int comp, const PaintSplitSkinParams& params, double h0)
{
    PsCone cone;
    cone.on    = paint_split_cone_on(params);
    if (!cone.on)
        return cone;
    cone.cos_t = std::cos(std::clamp(params.cone_deg, 0., 180.) * 3.14159265358979323846 / 180.);
    cone.ramp  = params.cone_ramp >= 0. ? params.cone_ramp : 2. * h0;
    cone.S     = &S;
    const size_t nf = S.indices.size(), nv = S.vertices.size();
    cone.fn.resize(nf);
    for (size_t f = 0; f < nf; ++f) {
        const Vec3i32& t = S.indices[f];
        const Vec3d    n = (S.vertices[t[1]] - S.vertices[t[0]]).cast<double>().cross((S.vertices[t[2]] - S.vertices[t[0]]).cast<double>());
        cone.fn[f]       = n.squaredNorm() > 0. ? Vec3d(n.normalized()) : Vec3d::Zero();
    }
    auto ekey = [](int a, int b) {
        if (a > b)
            std::swap(a, b);
        return (uint64_t(uint32_t(a)) << 32) | uint32_t(b);
    };
    // The paint line: S's edges used by one S facet, but not those bordering an excluded component (that wall is the
    // earlier cut's, and the claim reaches past it on purpose).
    std::vector<std::pair<uint64_t, uint32_t>> edges;
    edges.reserve(3 * nf);
    for (size_t f = 0; f < nf; ++f)
        for (int k = 0; k < 3; ++k)
            edges.emplace_back(ekey(S.indices[f][k], S.indices[f][(k + 1) % 3]), uint32_t(3 * f + size_t(k)));
    tbb::parallel_sort(edges.begin(), edges.end());
    std::vector<uint64_t> line_keys;
    cone.edge_line.assign(3 * nf, 0);
    for (size_t i = 0; i < edges.size();) {
        size_t e = i;
        while (e < edges.size() && edges[e].first == edges[i].first)
            ++e;
        if (e - i == 1)
            cone.edge_line[edges[i].second] = 1, line_keys.push_back(edges[i].first);
        i = e;
    }
    if (!params.exclude_components.empty() && !line_keys.empty()) {
        std::vector<uint64_t> excluded;
        for (size_t f = 0; f < region.surface.indices.size(); ++f) {
            const int c = region.facet_comp[f];
            if (c < 0 || c == comp ||
                std::find(params.exclude_components.begin(), params.exclude_components.end(), c) == params.exclude_components.end())
                continue;
            const Vec3i32& t = region.surface.indices[f];
            for (int k = 0; k < 3; ++k) {
                const uint64_t key = ekey(t[k], t[(k + 1) % 3]);
                if (std::binary_search(line_keys.begin(), line_keys.end(), key))
                    excluded.push_back(key);
            }
        }
        std::sort(excluded.begin(), excluded.end());
        for (const auto& [key, fk] : edges)
            if (cone.edge_line[fk] && std::binary_search(excluded.begin(), excluded.end(), key))
                cone.edge_line[fk] = 0;
    }
    cone.vert_line.assign(nv, 0);
    for (size_t f = 0; f < nf; ++f)
        for (int k = 0; k < 3; ++k)
            if (cone.edge_line[3 * f + size_t(k)])
                cone.vert_line[size_t(S.indices[f][k])] = cone.vert_line[size_t(S.indices[f][(k + 1) % 3])] = 1;
    cone.vstart.assign(nv + 1, 0);
    for (const Vec3i32& t : S.indices)
        for (int k = 0; k < 3; ++k)
            ++cone.vstart[size_t(t[k]) + 1];
    for (size_t v = 0; v < nv; ++v)
        cone.vstart[v + 1] += cone.vstart[v];
    cone.vfaces.resize(cone.vstart[nv]);
    {
        std::vector<uint32_t> fill(cone.vstart.begin(), cone.vstart.end() - 1);
        for (size_t f = 0; f < nf; ++f)
            for (int k = 0; k < 3; ++k)
                cone.vfaces[fill[size_t(S.indices[f][k])]++] = uint32_t(f);
    }
    if (params.cone_normal_mm > 0.) {
        // Regional normals: per vertex, the area-weighted normals of the selected facets whose centroid lies within the
        // radius (a hash grid of the centroids, cell = the radius).
        const double r = params.cone_normal_mm;
        std::vector<Vec3d> cen(nf), wn(nf);
        for (size_t f = 0; f < nf; ++f) {
            const Vec3i32& t = S.indices[f];
            cen[f] = (S.vertices[t[0]] + S.vertices[t[1]] + S.vertices[t[2]]).cast<double>() / 3.;
            wn[f]  = 0.5 * (S.vertices[t[1]] - S.vertices[t[0]]).cast<double>().cross((S.vertices[t[2]] - S.vertices[t[0]]).cast<double>());
        }
        auto cell_of = [r](const Vec3d& p) {
            return Vec3i32(int(std::floor(p.x() / r)), int(std::floor(p.y() / r)), int(std::floor(p.z() / r)));
        };
        auto ckey = [](const Vec3i32& c) {
            return (uint64_t(uint32_t(c.x() + (1 << 20)) & 0x1FFFFF) << 42) | (uint64_t(uint32_t(c.y() + (1 << 20)) & 0x1FFFFF) << 21) |
                   uint64_t(uint32_t(c.z() + (1 << 20)) & 0x1FFFFF);
        };
        std::vector<std::pair<uint64_t, uint32_t>> grid(nf);
        for (size_t f = 0; f < nf; ++f)
            grid[f] = { ckey(cell_of(cen[f])), uint32_t(f) };
        tbb::parallel_sort(grid.begin(), grid.end());
        cone.vn.assign(nv, Vec3d::Zero());
        std::vector<uint8_t> used(nv, 0);
        for (const Vec3i32& t : S.indices)
            used[size_t(t[0])] = used[size_t(t[1])] = used[size_t(t[2])] = 1;
        tbb::parallel_for(tbb::blocked_range<size_t>(0, nv), [&](const tbb::blocked_range<size_t>& rg) {
            for (size_t v = rg.begin(); v < rg.end(); ++v) {
                if (!used[v])
                    continue;
                const Vec3d   p  = S.vertices[v].cast<double>();
                const Vec3i32 c0 = cell_of(p);
                Vec3d         n  = Vec3d::Zero();
                for (int dz = -1; dz <= 1; ++dz)
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx) {
                            const uint64_t key = ckey(Vec3i32(c0.x() + dx, c0.y() + dy, c0.z() + dz));
                            auto it = std::lower_bound(grid.begin(), grid.end(), std::make_pair(key, uint32_t(0)));
                            for (; it != grid.end() && it->first == key; ++it)
                                if ((cen[it->second] - p).squaredNorm() <= r * r)
                                    n += wn[it->second];
                        }
                cone.vn[v] = n.squaredNorm() > 0. ? Vec3d(n.normalized()) : Vec3d::Zero();
            }
        });
    }
    return cone;
}

// R3's tie rule at a vertex or an edge of the rest's skin U: U's normal there from every U facet that meets it (the
// angle-weighted pseudo-normal at a vertex, the two facets' sum on an edge), not the normal of the one facet the tree
// happens to return. That facet was the first the tree found among equals, so the rule followed the tree's order (Rust
// P0, section 3.2: up to 0.8 mm on the owner's figure).
struct PsTieNormals
{
    const indexed_triangle_set* U{ nullptr };
    std::vector<uint32_t>       weld;          // per vertex: the lowest index of the vertices at its position
    std::vector<uint32_t>       vstart, vfaces; // U facets per welded vertex, by facet index
    std::vector<Vec3d>          fn;            // per U facet: unit outward normal

    void build(const indexed_triangle_set& u)
    {
        U               = &u;
        const size_t nv = u.vertices.size(), nf = u.indices.size();
        std::vector<uint32_t> order(nv);
        std::iota(order.begin(), order.end(), 0u);
        auto less = [&u](uint32_t a, uint32_t b) {
            const Vec3f &pa = u.vertices[a], &pb = u.vertices[b];
            if (pa.x() != pb.x())
                return pa.x() < pb.x();
            if (pa.y() != pb.y())
                return pa.y() < pb.y();
            if (pa.z() != pb.z())
                return pa.z() < pb.z();
            return a < b;
        };
        tbb::parallel_sort(order.begin(), order.end(), less);
        weld.resize(nv);
        for (size_t i = 0; i < nv;) {
            size_t e = i;
            while (e < nv && u.vertices[order[e]] == u.vertices[order[i]])
                weld[order[e++]] = order[i];
            i = e;
        }
        fn.resize(nf);
        vstart.assign(nv + 1, 0);
        for (size_t f = 0; f < nf; ++f) {
            const Vec3i32& t = u.indices[f];
            const Vec3d    n = (u.vertices[t[1]] - u.vertices[t[0]]).cast<double>().cross((u.vertices[t[2]] - u.vertices[t[0]]).cast<double>());
            fn[f]            = n.squaredNorm() > 0. ? Vec3d(n.normalized()) : Vec3d::Zero();
            for (int k = 0; k < 3; ++k)
                ++vstart[weld[size_t(t[k])] + 1];
        }
        for (size_t v = 0; v < nv; ++v)
            vstart[v + 1] += vstart[v];
        vfaces.resize(vstart[nv]);
        std::vector<uint32_t> fill(vstart.begin(), vstart.end() - 1);
        for (size_t f = 0; f < nf; ++f)
            for (int k = 0; k < 3; ++k)
                vfaces[fill[weld[size_t(u.indices[f][k])]]++] = uint32_t(f);
    }

    // The corner of U facet g at welded vertex w (-1 if none).
    int corner(uint32_t g, uint32_t w) const
    {
        for (int k = 0; k < 3; ++k)
            if (weld[size_t(U->indices[g][k])] == w)
                return k;
        return -1;
    }

    // U's normal at cu, the nearest point of U to the query, found on U facet fu. The terms are summed in a fixed order
    // (sorted), so the result does not depend on the facets' order either.
    Vec3d normal_at(int fu, const Vec3d& cu) const
    {
        const Vec3i32& t    = U->indices[size_t(fu)];
        const double   eps2 = 1e-8; // (1e-4 mm, as the cone's)
        auto           pos  = [this](int v) { return U->vertices[size_t(v)].cast<double>(); };
        std::vector<Vec3d> terms;
        for (int k = 0; k < 3 && terms.empty(); ++k)
            if ((pos(t[k]) - cu).squaredNorm() < eps2) {
                const uint32_t w = weld[size_t(t[k])];
                for (uint32_t i = vstart[w]; i < vstart[w + 1]; ++i) {
                    const uint32_t g = vfaces[i];
                    const int      c = corner(g, w);
                    const Vec3i32& tg = U->indices[g];
                    const Vec3d    a = pos(tg[(c + 1) % 3]) - pos(tg[c]), b = pos(tg[(c + 2) % 3]) - pos(tg[c]);
                    const double   la = a.norm(), lb = b.norm();
                    if (la > 0. && lb > 0.)
                        terms.push_back(std::acos(std::clamp(a.dot(b) / (la * lb), -1., 1.)) * fn[g]);
                }
            }
        for (int k = 0; k < 3 && terms.empty(); ++k) {
            const Vec3d  a = pos(t[k]), ab = pos(t[(k + 1) % 3]) - a;
            const double s = ab.squaredNorm() > 0. ? std::clamp((cu - a).dot(ab) / ab.squaredNorm(), 0., 1.) : 0.;
            if ((a + s * ab - cu).squaredNorm() >= eps2)
                continue;
            const uint32_t wa = weld[size_t(t[k])], wb = weld[size_t(t[(k + 1) % 3])];
            for (uint32_t i = vstart[wa]; i < vstart[wa + 1]; ++i)
                if (corner(vfaces[i], wb) >= 0)
                    terms.push_back(fn[vfaces[i]]);
        }
        if (terms.empty())
            return fn[size_t(fu)];
        std::sort(terms.begin(), terms.end(), [](const Vec3d& a, const Vec3d& b) {
            return a.x() != b.x() ? a.x() < b.x() : a.y() != b.y() ? a.y() < b.y() : a.z() < b.z();
        });
        Vec3d n = Vec3d::Zero();
        for (const Vec3d& x : terms)
            n += x;
        return n.squaredNorm() > 0. ? n : fn[size_t(fu)];
    }
};

struct PsValue
{
    double g{ 0. };        // the field (exact where its sign can change; otherwise a valid lower bound of |g|)
    float  d{ 0.f };       // distance to the part's skin
    bool   clip{ false };  // decided by the clip or the box, not by the skins
};

// g < 0 is the claim (or, with `complement`, its complement). g = max(+-f, clip, box) with
// f = max(ds - du, ds - reach[, ds - depth]): every term is 1- or 2-Lipschitz, so g is 2-Lipschitz.
struct PsField
{
    const AABBMesh*  ts{ nullptr };
    const AABBMesh*  tu{ nullptr };
    const PaintSplitOutside* outside{ nullptr };
    double           reach{ 0. }, depth{ 0. }, clip{ 0. };
    // R7c taper: f = ds - taper_c du, taper_c = cos(atan(taper)); 1 = R3's ds - du. On a flat patch the zero set then runs
    // from the paint line inward at atan(taper) off the normal, leaning into the claim (still 2-Lipschitz). R7d
    // taper_out: f = taper_c ds - du, the same wall mirrored about the paint line's normal (leaning out of the claim).
    double           taper_c{ 1. };
    bool             taper_out{ false };
    // R7d Shell: the wedge under a paint line in a crease (ds == du: the paint line is both skins' nearest point) is the
    // taper's limit, not R3's tie rule: leaning in (or straight) it is the rest's, so the wall runs straight on from the
    // selected skin's side of the crease; leaning out the piece takes the part of it within atan(taper) of the selected
    // skin's inward normal. R3's rule handed the leg the material under it inside the sack at taper 0 only (the owner's
    // flaps and holes at 0 %, 2026-12-04), and the formulas above hand a leaning-out piece the whole wedge.
    bool             shell_ties{ false };
    // R7c Shell (internal): floor_min > 0 claims only what lies deeper than it under the selection (the core); `fill`
    // (closed meshes) lifts Depth inside them (the cores the floor wraps, which go whole to the piece).
    double           floor_min{ 0. };
    const AABBMesh*  fill{ nullptr };
    // R7e Shell: the floor alone, the walls being built from the paint line (ps_shell_cutter): claimed within Depth under
    // the selection (leaning out, Depth under either skin, no farther than plain_reach from the selection), and where the
    // rest's skin is the nearer one only within line_exempt of the paint line (that is the walls' to decide; farther away
    // the nearest skin keeps a thin feature's far side with the rest). `line`: a ribbon along the paint line.
    bool             plain{ false };
    double           plain_reach{ 0. };
    const AABBMesh*  line{ nullptr };
    double           line_exempt{ 0. };
    // Outside the part (by the part's nearest facet, `part_tree`) the floor's claim runs on to plain_out from the selection
    // where the selection is the nearer skin, so the claim crosses the painted skin well clear of it (the floor band
    // alone, Depth either side of the skin, is too thin for the voxel at a small Depth).
    const AABBMesh*  part_tree{ nullptr };
    double           plain_out{ 0. };
    // The walls per facet of `line`: the paint line point, the ruling, across it and along the skin towards the rest, and
    // how far the claim may run past the wall's plane.
    const std::vector<Vec3d>*  wall_b{ nullptr };
    const std::vector<Vec3d>*  wall_d{ nullptr };
    const std::vector<Vec3d>*  wall_m{ nullptr };
    const std::vector<Vec3d>*  wall_m0{ nullptr };
    const std::vector<double>* wall_ov{ nullptr };
    bool             complement{ false };
    BoundingBoxf3    box;
    std::atomic<size_t>* queries{ nullptr };
    const PsCone*    cone{ nullptr }; // R3: on, or null / off for R2's field
    const PsTieNormals* tie{ nullptr }; // R3's tie rule over every U facet at a vertex or edge; null: the facet returned

    // The claim's own term f (< 0 = claimed) without the clip and the box, with R3's tie rule and gate: p's nearest
    // selected point cs on S facet fs, ds and du its distances to S and U; `nq` counts the extra queries.
    double claim_f(const Vec3d& p, double ds, int fs, const Vec3d& cs, double du, int fu, const Vec3d& cu, size_t& nq) const
    {
        if (plain) {
            // Near the paint line the nearest wall decides (wall_b ... per sample of the line, `line`'s facets): the claim
            // runs wall_ov past the wall's plane (into the blade, which cuts it back to the wall exactly), never farther.
            // The rest's material is claimed there only on the rest's side of the selection's normal plane and ahead
            // of the paint line along the ruling (the wedge a wall leaning out takes, and what the blade cuts away), so
            // a crease's other skin (a funnel's, a foot's top) is never the piece's.
            if (line != nullptr && wall_b != nullptr) {
                int          lf = -1;
                Vec3d        lc;
                const double w2 = line->squared_distance(p, lf, lc);
                ++nq;
                if (lf >= 0 && size_t(lf) < wall_b->size() && w2 <= line_exempt * line_exempt) {
                    const size_t i    = size_t(lf);
                    const Vec3d  v    = p - (*wall_b)[i];
                    const double side = v.dot((*wall_m)[i]) - (*wall_ov)[i];
                    const double rest = -v.dot((*wall_m0)[i]) - 0.02; // > 0: on the selection's side of its normal plane
                    bool         out_part = false;
                    if (part_tree != nullptr) {
                        int   fm = -1;
                        Vec3d cm;
                        part_tree->squared_distance(p, fm, cm);
                        ++nq;
                        out_part = fm >= 0 && (p - cm).dot(part_tree->normal_by_face_id(fm)) > 0.;
                    }
                    if (out_part)
                        return du < ds ? std::max({ ds - plain_out, side, rest }) : std::max({ -depth - ds, ds - plain_out, side });
                    if (du < ds)
                        return std::max({ du - depth, side, rest, -v.dot((*wall_d)[i]) - 0.02, ds - line_exempt });
                    return std::max(ds - depth, side);
                }
            }
            // Outside the part near the selection (its facet's side first; the part's own nearest facet then, so a point
            // across a gap in another body part stays inside): claimed out to plain_out, continuous with the floor's -Depth
            // on the skin.
            if (part_tree != nullptr && ds < plain_out && ds <= du && fs >= 0 && (p - cs).dot(ts->normal_by_face_id(fs)) > 0.) {
                int   fm = -1;
                Vec3d cm;
                part_tree->squared_distance(p, fm, cm);
                ++nq;
                if (fm >= 0 && (p - cm).dot(part_tree->normal_by_face_id(fm)) > 0.)
                    return std::max({ -depth - ds, ds - plain_out, ds - du });
            }
            double f = std::max(ds - depth, ds - plain_reach);
            if (f < 0. && du < ds)
                f = std::max(f, ds - du);
            return f;
        }
        // The depth under the skin: ds where the claim lies under its own skin. R7d: leaning out it also lies under the
        // rest's skin next to the paint line, where its depth is du (so the floor runs on under the rest, flat to the wall).
        const double dd     = taper_out ? std::min(ds, du) : ds;
        // The Shell's floors (the core's floor_min, Depth, and Depth lifted inside a filled core) on a claim term g.
        auto         floors = [&](double g) {
            if (floor_min > 0.)
                g = std::max(g, floor_min - dd);
            if (depth > 0. && dd > depth && g < 0. && fill != nullptr) {
                // Inside a filled core the depth does not count.
                int   ff = -1;
                Vec3d cf;
                fill->squared_distance(p, ff, cf);
                ++nq;
                if (ff < 0 || (p - cf).dot(fill->normal_by_face_id(ff)) >= 0.)
                    g = std::max(g, dd - depth);
            } else if (depth > 0.)
                g = std::max(g, dd - depth);
            return g;
        };
        double f = floors(std::max(taper_out ? taper_c * ds - du : ds - taper_c * du, ds - reach));
        // A tie: both skins' nearest point is the same point of the paint line (to float rounding: the two trees find it
        // on different facets).
        if (shell_ties && std::abs(ds - du) <= 1e-6 * (1. + ds) && (cs - cu).squaredNorm() <= 1e-8 * (1. + ds * ds)) {
            if (!taper_out || fs < 0)
                return std::max(f, 1e-9);
            const Vec3d  v = p - cs;
            const double l = v.norm();
            if (l <= 0. || -v.dot(ts->normal_by_face_id(fs)) < taper_c * l)
                return std::max(f, 1e-9);
            f = floors(std::max(-1e-9, ds - reach));
        }
        if (cone == nullptr || !cone->on)
            return f;
        // With a taper a tie (ds == du) is never claimed already: the tie rule is R3's, for straight walls only.
        if (!shell_ties && taper_c >= 1. && std::abs(ds - du) <= 1e-9 * (1. + ds) && fu >= 0) {
            // As near to the selected skin as to the rest: the wedge under a paint line in a crease, which R2 left to
            // rounding. It is the rest's where it lies under the rest's skin there (inside the sack a leg is fused
            // into), else the selection's (the leg's own inside next to the sack's wall).
            if ((p - cs).dot(tie != nullptr ? tie->normal_at(fu, cu) : tu->normal_by_face_id(fu)) < 0.)
                return std::max(f, 1e-9);
            // R7d: with the Shell's floors (the core's and a filled core's lift), which R7c dropped here: in a crease at
            // taper 0 the core then took the shallow wedge and a filled core lost its deep one (flaps and holes).
            f = floors(std::max(-1e-9, ds - reach));
        }
        if (cone->te != nullptr) {
            // Inside an earlier cut's territory nothing is gated: that wall is the earlier cut alone.
            ++nq;
            if (cone->te->squared_distance(p) < du * du)
                return f;
        }
        double k = 0.;
        if (cone->term(p, fs, cs, ds, k))
            f = std::max(f, k);
        return f;
    }

    double box_sdf(const Vec3d& p) const
    {
        const Vec3d  q = (p - 0.5 * (box.min + box.max)).cwiseAbs() - 0.5 * (box.max - box.min);
        const double out = q.cwiseMax(Vec3d::Zero()).norm();
        return out > 0. ? out : std::min(0., q.maxCoeff());
    }

    PsValue eval(const Vec3d& p) const
    {
        PsValue      out;
        const double bx = box_sdf(p);
        int          fs = -1;
        Vec3d        cs;
        const double ds = std::sqrt(ts->squared_distance(p, fs, cs));
        size_t       nq = 1;
        if (!complement && ds - reach > 0.) {
            // Beyond the reach: outside the claim whatever U says.
            out.g    = std::max(ds - reach, bx);
            out.d    = float(ds);
            out.clip = bx >= ds - reach;
            if (queries != nullptr)
                queries->fetch_add(nq, std::memory_order_relaxed);
            return out;
        }
        int          fu = -1;
        Vec3d        cu;
        const double du = std::sqrt(tu->squared_distance(p, fu, cu));
        ++nq;
        const double f = claim_f(p, ds, fs, cs, du, fu, cu, nq);
        double       v = complement ? -f : f;
        const double d = std::min(ds, du);
        out.d          = float(d);
        // The clip (the part dilated by `clip`) only where the point is surely outside the part. It can only win
        // where the distance to the skin exceeds it. Across a flood boundary g jumps, which the closure pass below
        // makes up for.
        if (d - clip > v && outside->flooded(p))
            v = d - clip, out.clip = true;
        if (bx > v)
            v = bx, out.clip = true;
        out.g = v;
        if (queries != nullptr)
            queries->fetch_add(nq, std::memory_order_relaxed);
        return out;
    }

    // The zero crossing on a -> b (signs of ga and gb differ; zero counts as positive), by Illinois regula falsi.
    double root(const Vec3d& a, const Vec3d& b, double ga, double gb, int iters, float* d_out) const
    {
        double t0 = 0., t1 = 1., f0 = ga, f1 = gb;
        int    side = 0;
        double t    = f0 / (f0 - f1);
        float  d    = 0.f;
        for (int it = 0; it < iters; ++it) {
            const PsValue v = eval(a + t * (b - a));
            d               = v.d;
            if (v.g == 0.)
                break;
            if ((v.g < 0.) == (f0 < 0.)) {
                t0 = t, f0 = v.g;
                if (side == -1)
                    f1 *= 0.5;
                side = -1;
            } else {
                t1 = t, f1 = v.g;
                if (side == 1)
                    f0 *= 0.5;
                side = 1;
            }
            t = (f0 * t1 - f1 * t0) / (f0 - f1);
        }
        if (d_out != nullptr)
            *d_out = d;
        return t;
    }
};

// Lattice keys: 21 bits per axis.
inline uint64_t ps_key(uint32_t i, uint32_t j, uint32_t k) { return (uint64_t(k) << 42) | (uint64_t(j) << 21) | uint64_t(i); }
inline uint32_t ps_ki(uint64_t key) { return uint32_t(key & 0x1FFFFF); }
inline uint32_t ps_kj(uint64_t key) { return uint32_t((key >> 21) & 0x1FFFFF); }
inline uint32_t ps_kk(uint64_t key) { return uint32_t(key >> 42); }

// ----------------------------------------------------------------------------------------- smoothing

// Taubin (lambda 0.5, mu -0.53) on the claim with a weight per vertex (0 = pinned).
void ps_taubin(indexed_triangle_set& its, const std::vector<float>& weight, int passes)
{
    const size_t nv = its.vertices.size();
    if (passes <= 0 || nv == 0 || weight.size() != nv)
        return;
    std::vector<std::pair<uint32_t, uint32_t>> pairs;
    pairs.reserve(its.indices.size() * 6);
    for (const Vec3i32& t : its.indices)
        for (int k = 0; k < 3; ++k) {
            pairs.emplace_back(uint32_t(t[k]), uint32_t(t[(k + 1) % 3]));
            pairs.emplace_back(uint32_t(t[(k + 1) % 3]), uint32_t(t[k]));
        }
    tbb::parallel_sort(pairs.begin(), pairs.end());
    pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
    std::vector<uint32_t> start(nv + 1, 0), nbr(pairs.size());
    for (const auto& p : pairs)
        ++start[p.first + 1];
    for (size_t v = 0; v < nv; ++v)
        start[v + 1] += start[v];
    for (size_t i = 0; i < pairs.size(); ++i)
        nbr[i] = pairs[i].second;
    std::vector<Vec3f> next(nv);
    auto step = [&](float factor) {
        tbb::parallel_for(tbb::blocked_range<size_t>(0, nv), [&](const tbb::blocked_range<size_t>& r) {
            for (size_t v = r.begin(); v < r.end(); ++v) {
                const Vec3f p = its.vertices[v];
                if (weight[v] <= 0.f || start[v + 1] == start[v]) {
                    next[v] = p;
                    continue;
                }
                Vec3f c = Vec3f::Zero();
                for (uint32_t i = start[v]; i < start[v + 1]; ++i)
                    c += its.vertices[nbr[i]];
                c /= float(start[v + 1] - start[v]);
                next[v] = p + factor * weight[v] * (c - p);
            }
        });
        its.vertices.swap(next);
    };
    for (int i = 0; i < passes; ++i) {
        step(0.5f);
        step(-0.53f);
    }
}

// ----------------------------------------------------------------------------------------- near-skin refinement

// Splits every edge with an end within `band` of the skin (a claim triangle meeting the skin at a shallow angle
// can cross it with both corners farther out than that) and puts the new vertex on the zero set
// (searched along the edge's normal). Conforming: each triangle is split by the pattern of its split edges.
void ps_refine_near_skin(indexed_triangle_set& its, std::vector<float>& dist, const PsField& field, double band)
{
    const size_t nt = its.indices.size();
    std::vector<Vec3f> tn(nt);
    for (size_t f = 0; f < nt; ++f) {
        const Vec3i32& t = its.indices[f];
        tn[f]            = (its.vertices[t[1]] - its.vertices[t[0]]).cross(its.vertices[t[2]] - its.vertices[t[0]]);
    }
    auto ekey = [](int a, int b) {
        if (a > b)
            std::swap(a, b);
        return (uint64_t(uint32_t(a)) << 32) | uint32_t(b);
    };
    // The edges to split, with the summed normals of their triangles.
    std::vector<std::pair<uint64_t, uint32_t>> edges;
    for (size_t f = 0; f < nt; ++f) {
        const Vec3i32& t = its.indices[f];
        for (int k = 0; k < 3; ++k) {
            const int a = t[k], b = t[(k + 1) % 3];
            if (std::min(dist[size_t(a)], dist[size_t(b)]) < band)
                edges.emplace_back(ekey(a, b), uint32_t(f));
        }
    }
    if (edges.empty())
        return;
    tbb::parallel_sort(edges.begin(), edges.end());
    std::vector<uint64_t> keys;
    std::vector<Vec3f>    normal;
    for (size_t i = 0; i < edges.size();) {
        size_t e = i;
        Vec3f  n = Vec3f::Zero();
        for (; e < edges.size() && edges[e].first == edges[i].first; ++e)
            n += tn[edges[e].second];
        keys.push_back(edges[i].first);
        normal.push_back(n);
        i = e;
    }
    const size_t       base = its.vertices.size();
    std::vector<Vec3f> mid(keys.size());
    std::vector<float> mid_d(keys.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, keys.size()), [&](const tbb::blocked_range<size_t>& r) {
        for (size_t i = r.begin(); i < r.end(); ++i) {
            const Vec3d  a = its.vertices[size_t(keys[i] >> 32)].cast<double>(), b = its.vertices[size_t(keys[i] & 0xFFFFFFFFu)].cast<double>();
            const Vec3d  m = 0.5 * (a + b);
            const double half = 0.5 * (b - a).norm();
            Vec3d        n    = normal[i].cast<double>();
            const double nl   = n.norm();
            mid[i]            = m.cast<float>();
            mid_d[i]          = 0.5f * (dist[size_t(keys[i] >> 32)] + dist[size_t(keys[i] & 0xFFFFFFFFu)]);
            if (nl <= 0. || half <= 0.)
                continue;
            n /= nl;
            const PsValue v0 = field.eval(m);
            mid_d[i]         = v0.d;
            if (v0.g == 0.)
                continue;
            // Outward (towards positive g) along the normal when inside, inward when outside.
            const Vec3d   q  = v0.g < 0. ? Vec3d(m + half * n) : Vec3d(m - half * n);
            const PsValue v1 = field.eval(q);
            if ((v1.g < 0.) == (v0.g < 0.))
                continue; // no crossing within half an edge: keep the midpoint
            float        d = v0.d;
            const double t = std::clamp(field.root(m, q, v0.g, v1.g, 4, &d), 0., 1.);
            mid[i]         = (m + t * (q - m)).cast<float>();
            mid_d[i]       = d;
        }
    });
    its.vertices.insert(its.vertices.end(), mid.begin(), mid.end());
    dist.insert(dist.end(), mid_d.begin(), mid_d.end());
    auto split_of = [&](int a, int b) -> int {
        const uint64_t k  = ekey(a, b);
        auto           it = std::lower_bound(keys.begin(), keys.end(), k);
        return it != keys.end() && *it == k ? int(base + size_t(it - keys.begin())) : -1;
    };
    std::vector<Vec3i32> out;
    out.reserve(nt + 3 * keys.size());
    for (size_t f = 0; f < nt; ++f) {
        const Vec3i32 t = its.indices[f];
        const int     m[3] = { split_of(t[0], t[1]), split_of(t[1], t[2]), split_of(t[2], t[0]) };
        const int     n    = (m[0] >= 0) + (m[1] >= 0) + (m[2] >= 0);
        if (n == 0)
            out.push_back(t);
        else if (n == 3) {
            out.emplace_back(t[0], m[0], m[2]);
            out.emplace_back(m[0], t[1], m[1]);
            out.emplace_back(m[2], m[1], t[2]);
            out.emplace_back(m[0], m[1], m[2]);
        } else if (n == 1) {
            const int k = m[0] >= 0 ? 0 : m[1] >= 0 ? 1 : 2; // edge k runs t[k] -> t[k+1]
            const int a = t[k], b = t[(k + 1) % 3], c = t[(k + 2) % 3];
            out.emplace_back(a, m[k], c);
            out.emplace_back(m[k], b, c);
        } else {
            const int k = m[0] < 0 ? 0 : m[1] < 0 ? 1 : 2; // the edge NOT split runs t[k] -> t[k+1]
            const int a = t[k], b = t[(k + 1) % 3], c = t[(k + 2) % 3];
            const int mb = m[(k + 1) % 3], mc = m[(k + 2) % 3]; // on b -> c and c -> a
            out.emplace_back(mb, c, mc);
            // The quad a, b, mb, mc: the shorter diagonal.
            if ((its.vertices[size_t(a)] - its.vertices[size_t(mb)]).squaredNorm() <
                (its.vertices[size_t(b)] - its.vertices[size_t(mc)]).squaredNorm()) {
                out.emplace_back(a, b, mb);
                out.emplace_back(a, mb, mc);
            } else {
                out.emplace_back(a, b, mc);
                out.emplace_back(b, mb, mc);
            }
        }
    }
    its.indices.swap(out);
}

// ----------------------------------------------------------------------------------------- the dense field (P2)

indexed_triangle_set ps_dense_claim(const indexed_triangle_set& mesh, const indexed_triangle_set& S, const indexed_triangle_set& U,
                                    const BoundingBoxf3& sb, const BoundingBoxf3& mb, const PaintSplitSkinParams& params,
                                    PaintSplitClaimStats& stats)
{
    const auto   t0    = PsClock::now();
    const double depth = std::max(0., params.depth);
    const double reach = depth > 0. ? depth : std::min(0.5 * sb.size().norm() + 5., 0.5 * mb.size().norm());
    BoundingBoxf3 box(sb.min - Vec3d::Constant(reach + 1.), sb.max + Vec3d::Constant(reach + 1.));
    box.min = box.min.cwiseMax(mb.min - Vec3d::Constant(1.));
    box.max = box.max.cwiseMin(mb.max + Vec3d::Constant(1.));
    const Vec3d size = box.size();
    double      h    = params.voxel;
    if (h <= 0.)
        h = std::max(0.15, std::cbrt(size.x() * size.y() * size.z() / double(std::max<size_t>(1000, params.max_samples))));
    stats.voxel = stats.near_skin_voxel = h;
    const int      nx = int(std::ceil(size.x() / h)) + 3, ny = int(std::ceil(size.y() / h)) + 3, nz = int(std::ceil(size.z() / h)) + 3;
    const Vec3d    origin = box.min - Vec3d::Constant(h);
    const AABBMesh tree_s(S), tree_u(U);
    const float    out_v = float(2. * h);
    std::vector<float> phi(size_t(nx) * size_t(ny) * size_t(nz), out_v);
    stats.setup_s = ps_secs_since(t0);
    const auto t1 = PsClock::now();
    tbb::parallel_for(tbb::blocked_range<int>(1, nz - 1), [&](const tbb::blocked_range<int>& range) {
        for (int k = range.begin(); k < range.end(); ++k)
            for (int j = 1; j < ny - 1; ++j)
                for (int i = 1; i < nx - 1; ++i) {
                    const Vec3d  p  = origin + h * Vec3d(i, j, k);
                    const double ds = std::sqrt(tree_s.squared_distance(p));
                    float        v;
                    if (ds > reach + h)
                        v = out_v;
                    else if (depth > 0. && ds > depth)
                        v = float(std::min(ds - depth, 2. * h));
                    else {
                        const double du = std::sqrt(tree_u.squared_distance(p));
                        double       f  = ds - du;
                        if (depth > 0.)
                            f = std::max(f, ds - depth);
                        v = float(std::clamp(f, -2. * h, 2. * h));
                    }
                    phi[(size_t(k) * size_t(ny) + size_t(j)) * size_t(nx) + size_t(i)] = v;
                }
    });
    stats.samples = phi.size();
    stats.field_s = ps_secs_since(t1);
    const auto           t2    = PsClock::now();
    indexed_triangle_set claim = mesh_dense_field(phi, nx, ny, nz, origin, h);
    // Outward, whichever way the mesher winds.
    if (its_volume(claim) < 0.)
        its_flip_triangles(claim);
    stats.mesh_s    = ps_secs_since(t2);
    stats.triangles = claim.indices.size();
    return claim;
}

PaintSplitClaim ps_shell_cutter(const indexed_triangle_set& mesh, const PaintSplitPart* part, const PaintSplitRegion& region, int comp,
                                const PaintSplitSkinParams& params);

// R7c: the Shell's internal variants of the field (PsField::floor_min, PsField::fill).
struct PsShellExtra
{
    bool            shell{ true };
    double          floor_min{ 0. };
    const AABBMesh* fill{ nullptr };
    // R7e: PsField::plain and its settings.
    bool            plain{ false };
    double          plain_reach{ 0. };
    const AABBMesh* line{ nullptr };
    double          line_exempt{ 0. };
    const AABBMesh* part_tree{ nullptr };
    double          plain_out{ 0. };
    const std::vector<Vec3d>*  wall_b{ nullptr };
    const std::vector<Vec3d>*  wall_d{ nullptr };
    const std::vector<Vec3d>*  wall_m{ nullptr };
    const std::vector<Vec3d>*  wall_m0{ nullptr };
    const std::vector<double>* wall_ov{ nullptr };
};

PaintSplitClaim ps_nearest_cutter(const indexed_triangle_set& mesh, const PaintSplitPart* part, const PaintSplitRegion& region, int comp,
                                  const PaintSplitSkinParams& params, const PsShellExtra* extra = nullptr)
{
    PaintSplitClaim out;
    if (region.error != PaintSplitError::None || comp < 0 || size_t(comp) >= region.num_components() || mesh.indices.empty())
        return out;
    // R7c: the Shell style is two field claims (Depth and unlimited) and the cores between them.
    if (params.style == PaintSplitStyle::Shell)
        return ps_shell_cutter(mesh, part, region, comp, params);
    const std::atomic<bool>* cancel_flag = params.cancel;
    auto canceled = [cancel_flag]() { return cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed); };
    auto stop     = [&out]() {
        out.mesh.clear();
        out.stats.canceled = true;
        return out;
    };
    const auto t0 = PsClock::now();
    // The skin split in two: this component's selected facets, and every other facet of the part (R2: but for the
    // excluded components, whose territory an earlier cut of the same pass took).
    indexed_triangle_set S, U;
    S.vertices = region.surface.vertices;
    U.vertices = region.surface.vertices;
    double area_s = 0., area_u = 0.;
    for (size_t f = 0; f < region.surface.indices.size(); ++f) {
        const Vec3i32& t = region.surface.indices[f];
        const double   a = 0.5 * double((region.surface.vertices[t[1]] - region.surface.vertices[t[0]])
                                            .cross(region.surface.vertices[t[2]] - region.surface.vertices[t[0]])
                                            .norm());
        const int c = region.facet_comp[f];
        if (c == comp)
            S.indices.push_back(t), area_s += a;
        else if (c < 0 || std::find(params.exclude_components.begin(), params.exclude_components.end(), c) == params.exclude_components.end())
            U.indices.push_back(t), area_u += a;
    }
    if (S.indices.empty() || U.indices.empty())
        return out;
    BoundingBoxf3 sb, mb;
    for (const Vec3i32& t : S.indices)
        for (int k = 0; k < 3; ++k)
            sb.merge(S.vertices[t[k]].cast<double>());
    for (const Vec3f& v : mesh.vertices)
        mb.merge(v.cast<double>());
    PaintSplitClaimStats& st = out.stats;
    if (params.dense) {
        out.mesh = ps_dense_claim(mesh, S, U, sb, mb, params, st);
        return out;
    }

    const double depth = std::max(0., params.depth);
    // With filled cores the depth is lifted inside them: the reach is the unlimited one.
    const bool   filled = extra != nullptr && extra->fill != nullptr;
    const double taper_c = params.taper_pct > 0. ? std::cos(paint_split_taper_angle(params.taper_pct)) : 1.;
    const bool   taper_out = params.taper_out && taper_c < 1.;
    // R7d: leaning out, the wall's foot lies Depth under the rest's skin, Depth / taper_c from the selection.
    const double reach = extra != nullptr && extra->plain ? std::max({ extra->plain_reach, extra->plain_out, extra->wall_b != nullptr ? extra->line_exempt : 0. }) :
                         depth > 0. && !filled          ? (taper_out ? depth / taper_c : depth) :
                                                           std::min(0.5 * sb.size().norm() + 5., 0.5 * mb.size().norm());
    BoundingBoxf3 box(sb.min - Vec3d::Constant(reach + 1.), sb.max + Vec3d::Constant(reach + 1.));
    // R7e: the plain floor's claim outside the skin must not be clipped thinner than a voxel at the part's box (a coarse
    // preview lost the feet's soles).
    const double box_out = 1. + (extra != nullptr && extra->plain ? extra->plain_out + 2. * (params.voxel > 0. ? params.voxel : 0.6) : 0.);
    box.min = box.min.cwiseMax(mb.min - Vec3d::Constant(box_out));
    box.max = box.max.cwiseMin(mb.max + Vec3d::Constant(box_out));
    // 0.6 mm by default: on the owner's figure (455k facets) 0.4 mm halved the face's roughness again but doubled
    // the booleans' time; the seam gets its fine voxel from the near-skin refinement instead (0.075 mm).
    const double h0 = params.voxel > 0. ? params.voxel : 0.6;

    const AABBMesh tree_s(S), tree_u(U);
    const double skin_s = std::clamp(params.skin_smoothing, 0., 1.);
    if (canceled())
        return stop();
    const double                             margin = std::max(8. * h0, 1.) + 1.;
    std::shared_ptr<const PaintSplitOutside> outside_ptr =
        part != nullptr ? ps_part_outside(*part, margin) : std::make_shared<const PaintSplitOutside>(mesh, margin);
    const PaintSplitOutside& outside = *outside_ptr;
    if (canceled())
        return stop();
    std::atomic<size_t> queries{ 0 };
    PsField             field;
    field.ts         = &tree_s;
    field.tu         = &tree_u;
    field.outside    = &outside;
    field.reach      = reach + h0;
    field.depth      = depth;
    field.taper_c    = taper_c;
    field.taper_out  = taper_out;
    field.shell_ties = extra != nullptr && extra->shell;
    if (extra != nullptr) {
        field.floor_min = extra->floor_min;
        field.fill      = extra->fill;
        if (extra->plain) {
            field.plain       = true;
            field.shell_ties  = false;
            field.plain_reach = extra->plain_reach;
            field.line        = extra->line;
            field.line_exempt = extra->line_exempt;
            field.part_tree   = extra->part_tree;
            field.plain_out   = extra->plain_out;
            field.wall_b      = extra->wall_b;
            field.wall_d      = extra->wall_d;
            field.wall_m      = extra->wall_m;
            field.wall_m0     = extra->wall_m0;
            field.wall_ov     = extra->wall_ov;
            field.reach       = std::max({ extra->plain_reach, extra->plain_out, extra->wall_b != nullptr ? extra->line_exempt : 0. }) + h0;
        }
    }
    field.clip       = std::max(8. * h0, 1.);
    field.complement = params.allow_complement && area_s > area_u;
    // Outside the box counts as outside the cutter: for the complement that would claim it, so its box holds
    // the whole part and the clip shell round it.
    if (field.complement)
        box = BoundingBoxf3(mb.min - Vec3d::Constant(field.clip + 2. * h0), mb.max + Vec3d::Constant(field.clip + 2. * h0));
    field.box = box;
    field.queries    = &queries;
    // R3: the normal-cone gate (and the tie rule that comes with it).
    PsCone                    cone = ps_make_cone(region, S, comp, params, h0);
    std::unique_ptr<AABBMesh> tree_e;
    indexed_triangle_set      E; // the tree keeps a pointer to it
    if (cone.on && !params.exclude_components.empty()) {
        E.vertices = region.surface.vertices;
        for (size_t f = 0; f < region.surface.indices.size(); ++f) {
            const int c = region.facet_comp[f];
            if (c >= 0 && c != comp &&
                std::find(params.exclude_components.begin(), params.exclude_components.end(), c) != params.exclude_components.end())
                E.indices.push_back(region.surface.indices[f]);
        }
        if (!E.indices.empty()) {
            tree_e  = std::make_unique<AABBMesh>(E);
            cone.te = tree_e.get();
        }
    }
    field.cone = cone.on ? &cone : nullptr;
    PsTieNormals tie;
    if (cone.on && !PaintSplitDetail::engine_switches().tie_first_facet) {
        tie.build(U);
        field.tie = &tie;
    }
    out.complement   = field.complement;
    st.complement    = field.complement;
    st.setup_s       = ps_secs_since(t0);

    // ---- E1: coarse to fine. The top cells are 2^L fine voxels, about 4 mm.
    const auto t1 = PsClock::now();
    int        L  = 0;
    while (L < 8 && h0 * double(1 << (L + 1)) <= 4.5)
        ++L;
    const Vec3d    origin = box.min - Vec3d::Constant(h0);
    const Vec3d    span   = box.size() + Vec3d::Constant(2. * h0);
    const uint32_t top    = 1u << L;
    uint32_t       ntop[3];
    for (int a = 0; a < 3; ++a)
        ntop[a] = uint32_t(std::ceil(span(a) / (h0 * double(top)))) + 1;
    if (uint64_t(ntop[0]) * top >= (1u << 21) || uint64_t(ntop[1]) * top >= (1u << 21) || uint64_t(ntop[2]) * top >= (1u << 21)) {
        BOOST_LOG_TRIVIAL(error) << "Paint split: the claim's lattice is too large";
        return out;
    }
    auto node_pos = [&](double i, double j, double k) { return Vec3d(origin + h0 * Vec3d(i, j, k)); };

    std::vector<uint64_t> cells; // cell keys in units of the current level
    cells.reserve(size_t(ntop[0]) * ntop[1] * ntop[2]);
    for (uint32_t k = 0; k < ntop[2]; ++k)
        for (uint32_t j = 0; j < ntop[1]; ++j)
            for (uint32_t i = 0; i < ntop[0]; ++i)
                cells.push_back(ps_key(i, j, k));
    int    level = L;
    size_t evaluated = 0, prev_kept = 0;
    for (;; --level) {
        const double          size = double(1u << level);
        const double          lim  = std::sqrt(3.) * size * h0 * 1.001 + 1e-9; // 2 x the half-diagonal
        std::vector<uint8_t>  keep(cells.size(), 0);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, cells.size()), [&](const tbb::blocked_range<size_t>& r) {
            if (canceled())
                return;
            for (size_t c = r.begin(); c < r.end(); ++c) {
                const uint64_t key = cells[c];
                const Vec3d    p   = node_pos((ps_ki(key) + 0.5) * size, (ps_kj(key) + 0.5) * size, (ps_kk(key) + 0.5) * size);
                keep[c]            = std::abs(field.eval(p).g) <= lim;
            }
        });
        if (canceled())
            return stop();
        evaluated += cells.size();
        size_t w = 0;
        for (size_t c = 0; c < cells.size(); ++c)
            if (keep[c])
                cells[w++] = cells[c];
        cells.resize(w);
        if (level == 0)
            break;
        // The cell budget: a surface's cells grow about 4 times per level, so stop where the next level would not
        // fit. The voxel then doubles once per level short of the finest.
        // The growth from the last level predicts the next one better once the cells are small.
        const double growth = prev_kept > 0 ? std::max(4., double(cells.size()) / double(prev_kept)) : 4.;
        if (growth * double(cells.size()) > double(std::max<size_t>(1000, params.max_cells)))
            break;
        prev_kept = cells.size();
        std::vector<uint64_t> next(cells.size() * 8);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, cells.size()), [&](const tbb::blocked_range<size_t>& r) {
            for (size_t c = r.begin(); c < r.end(); ++c) {
                const uint32_t i = 2 * ps_ki(cells[c]), j = 2 * ps_kj(cells[c]), k = 2 * ps_kk(cells[c]);
                for (int q = 0; q < 8; ++q)
                    next[8 * c + size_t(q)] = ps_key(i + (q & 1), j + ((q >> 1) & 1), k + ((q >> 2) & 1));
            }
        });
        cells.swap(next);
    }
    const uint32_t step = 1u << level; // fine voxels per cell
    const double   h    = h0 * double(step);
    st.voxel            = h;

    // The cells' corners, evaluated once each; then the closure pass: a cell whose face to a cell outside the set
    // changes sign takes that neighbour in too, until no face of the set does. The claim is then closed even where
    // g jumps (at the clip's flood boundary) and the Lipschitz skip was wrong there.
    tbb::parallel_sort(cells.begin(), cells.end());
    std::vector<uint64_t> nodes;
    std::vector<PsValue>  nval;
    auto corner_key = [step](uint64_t cell, int q) {
        return ps_key((ps_ki(cell) + uint32_t(q & 1)) * step, (ps_kj(cell) + uint32_t((q >> 1) & 1)) * step,
                      (ps_kk(cell) + uint32_t((q >> 2) & 1)) * step);
    };
    auto add_nodes = [&](const std::vector<uint64_t>& new_cells) {
        std::vector<uint64_t> add(new_cells.size() * 8);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, new_cells.size()), [&](const tbb::blocked_range<size_t>& r) {
            for (size_t c = r.begin(); c < r.end(); ++c)
                for (int q = 0; q < 8; ++q)
                    add[8 * c + size_t(q)] = corner_key(new_cells[c], q);
        });
        tbb::parallel_sort(add.begin(), add.end());
        add.erase(std::unique(add.begin(), add.end()), add.end());
        std::vector<uint64_t> fresh;
        fresh.reserve(add.size());
        for (uint64_t k : add)
            if (!std::binary_search(nodes.begin(), nodes.end(), k))
                fresh.push_back(k);
        std::vector<PsValue> fv(fresh.size());
        tbb::parallel_for(tbb::blocked_range<size_t>(0, fresh.size()), [&](const tbb::blocked_range<size_t>& r) {
            if (canceled())
                return;
            for (size_t n = r.begin(); n < r.end(); ++n)
                fv[n] = field.eval(node_pos(ps_ki(fresh[n]), ps_kj(fresh[n]), ps_kk(fresh[n])));
        });
        std::vector<uint64_t> mk;
        std::vector<PsValue>  mv;
        mk.reserve(nodes.size() + fresh.size());
        mv.reserve(nodes.size() + fresh.size());
        size_t x = 0, y = 0;
        while (x < nodes.size() || y < fresh.size())
            if (y == fresh.size() || (x < nodes.size() && nodes[x] < fresh[y]))
                mk.push_back(nodes[x]), mv.push_back(nval[x++]);
            else
                mk.push_back(fresh[y]), mv.push_back(fv[y++]);
        nodes.swap(mk);
        nval.swap(mv);
    };
    add_nodes(cells);
    size_t                closure_added = 0;
    std::vector<uint64_t> frontier      = cells;
    for (int pass = 0; pass < 100000 && !frontier.empty(); ++pass) {
        tbb::enumerable_thread_specific<std::vector<uint64_t>> found;
        tbb::parallel_for(tbb::blocked_range<size_t>(0, frontier.size()), [&](const tbb::blocked_range<size_t>& r) {
            std::vector<uint64_t>& out = found.local();
            for (size_t c = r.begin(); c < r.end(); ++c) {
                const uint64_t cell = frontier[c];
                bool           in[8];
                for (int q = 0; q < 8; ++q)
                    in[q] = nval[size_t(std::lower_bound(nodes.begin(), nodes.end(), corner_key(cell, q)) - nodes.begin())].g < 0.;
                const uint32_t ijk[3] = { ps_ki(cell), ps_kj(cell), ps_kk(cell) };
                for (int axis = 0; axis < 3; ++axis)
                    for (int side = 0; side < 2; ++side) {
                        int n_in = 0;
                        for (int q = 0; q < 8; ++q)
                            if (((q >> axis) & 1) == side)
                                n_in += in[q];
                        if (n_in == 0 || n_in == 4)
                            continue;
                        if (side == 0 && ijk[axis] == 0)
                            continue;
                        uint32_t nb[3] = { ijk[0], ijk[1], ijk[2] };
                        nb[axis]       = side == 0 ? nb[axis] - 1 : nb[axis] + 1;
                        out.push_back(ps_key(nb[0], nb[1], nb[2]));
                    }
            }
        });
        std::vector<uint64_t> cand;
        for (const std::vector<uint64_t>& f : found)
            cand.insert(cand.end(), f.begin(), f.end());
        std::sort(cand.begin(), cand.end());
        cand.erase(std::unique(cand.begin(), cand.end()), cand.end());
        cand.erase(std::remove_if(cand.begin(), cand.end(), [&](uint64_t k) { return std::binary_search(cells.begin(), cells.end(), k); }),
                   cand.end());
        if (cand.empty() || canceled())
            break;
        add_nodes(cand);
        std::vector<uint64_t> merged(cells.size() + cand.size());
        std::merge(cells.begin(), cells.end(), cand.begin(), cand.end(), merged.begin());
        cells.swap(merged);
        closure_added += cand.size();
        frontier.swap(cand);
    }
    if (canceled())
        return stop();
    st.cells = cells.size();
    st.samples  = evaluated + nodes.size();
    st.field_s  = ps_secs_since(t1);

    // ---- S1: marching tetrahedra (Kuhn split, consistent across cells) with exact roots.
    const auto t2      = PsClock::now();
    auto       node_of = [&](uint64_t key) { return uint32_t(std::lower_bound(nodes.begin(), nodes.end(), key) - nodes.begin()); };
    using Tri          = std::array<uint64_t, 3>; // edge keys (node pairs)
    tbb::enumerable_thread_specific<std::vector<Tri>> tls;
    static const int kuhn[6][4] = { { 0, 1, 3, 7 }, { 0, 1, 5, 7 }, { 0, 2, 3, 7 }, { 0, 2, 6, 7 }, { 0, 4, 5, 7 }, { 0, 4, 6, 7 } };
    auto ekey = [](uint32_t a, uint32_t b) {
        if (a > b)
            std::swap(a, b);
        return (uint64_t(a) << 32) | uint64_t(b);
    };
    tbb::parallel_for(tbb::blocked_range<size_t>(0, cells.size()), [&](const tbb::blocked_range<size_t>& r) {
        std::vector<Tri>& tris = tls.local();
        for (size_t c = r.begin(); c < r.end(); ++c) {
            const uint32_t i = ps_ki(cells[c]) * step, j = ps_kj(cells[c]) * step, k = ps_kk(cells[c]) * step;
            uint32_t       cn[8];
            bool           in[8];
            int            nin = 0;
            for (int q = 0; q < 8; ++q) {
                cn[q] = node_of(ps_key(i + (q & 1) * step, j + ((q >> 1) & 1) * step, k + ((q >> 2) & 1) * step));
                in[q] = nval[cn[q]].g < 0.;
                nin += in[q];
            }
            if (nin == 0 || nin == 8)
                continue;
            for (const auto& tet : kuhn) {
                int ins[4], outs[4], ni = 0, no = 0;
                for (int q = 0; q < 4; ++q)
                    (in[tet[q]] ? ins[ni++] : outs[no++]) = tet[q];
                if (ni == 0 || no == 0)
                    continue;
                // Corner positions in cell units, for the orientation test.
                auto cp = [](int q) { return Vec3d(q & 1, (q >> 1) & 1, (q >> 2) & 1); };
                Vec3d in_c = Vec3d::Zero(), out_c = Vec3d::Zero();
                for (int q = 0; q < ni; ++q)
                    in_c += cp(ins[q]) / double(ni);
                for (int q = 0; q < no; ++q)
                    out_c += cp(outs[q]) / double(no);
                const Vec3d dir = out_c - in_c; // the claim's outward normal points from inside to outside
                auto emit = [&](std::array<std::pair<int, int>, 3> e) {
                    Vec3d m[3];
                    for (int q = 0; q < 3; ++q)
                        m[q] = 0.5 * (cp(e[q].first) + cp(e[q].second));
                    if ((m[1] - m[0]).cross(m[2] - m[0]).dot(dir) < 0.)
                        std::swap(e[1], e[2]);
                    tris.push_back({ ekey(cn[e[0].first], cn[e[0].second]), ekey(cn[e[1].first], cn[e[1].second]),
                                     ekey(cn[e[2].first], cn[e[2].second]) });
                };
                if (ni == 1)
                    emit({ { { ins[0], outs[0] }, { ins[0], outs[1] }, { ins[0], outs[2] } } });
                else if (no == 1)
                    emit({ { { ins[0], outs[0] }, { ins[1], outs[0] }, { ins[2], outs[0] } } });
                else {
                    // A quad: (i0,o0) (i0,o1) (i1,o1) (i1,o0) in order round it.
                    emit({ { { ins[0], outs[0] }, { ins[0], outs[1] }, { ins[1], outs[1] } } });
                    emit({ { { ins[0], outs[0] }, { ins[1], outs[1] }, { ins[1], outs[0] } } });
                }
            }
        }
    });
    std::vector<Tri> tris;
    for (std::vector<Tri>& t : tls)
        tris.insert(tris.end(), t.begin(), t.end());
    // In a fixed order (by their edge keys, which do not depend on the threads): the thread-local lists come in any
    // order, and the refinement's summed normals, the smoothing's input and Manifold's import all follow it, so an
    // unsorted claim differed run to run (Rust P0, sections 3.1 and 3.3). Each triangle keeps its own corner order.
    if (!PaintSplitDetail::engine_switches().claim_unsorted)
        tbb::parallel_sort(tris.begin(), tris.end());
    std::vector<uint64_t> edges;
    edges.reserve(tris.size() * 3 / 2 + 16);
    for (const Tri& t : tris)
        edges.insert(edges.end(), t.begin(), t.end());
    tbb::parallel_sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());

    indexed_triangle_set claim;
    claim.vertices.resize(edges.size());
    std::vector<float> dist(edges.size());
    const int          iters = std::max(0, params.root_iterations);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, edges.size()), [&](const tbb::blocked_range<size_t>& r) {
        if (canceled())
            return;
        for (size_t e = r.begin(); e < r.end(); ++e) {
            const uint32_t a = uint32_t(edges[e] >> 32), b = uint32_t(edges[e] & 0xFFFFFFFFu);
            const Vec3d    pa = node_pos(ps_ki(nodes[a]), ps_kj(nodes[a]), ps_kk(nodes[a]));
            const Vec3d    pb = node_pos(ps_ki(nodes[b]), ps_kj(nodes[b]), ps_kk(nodes[b]));
            const double   ga = nval[a].g, gb = nval[b].g;
            double         t;
            float          d;
            if ((nval[a].clip && nval[b].clip) || iters == 0) {
                // The clip shell outside the part (or linear roots asked for): linear is enough.
                t = ga / (ga - gb);
                d = float((1. - t) * nval[a].d + t * nval[b].d);
            } else
                t = field.root(pa, pb, ga, gb, iters, &d);
            t                 = std::clamp(t, 0.01, 0.99); // keep the vertices of one corner apart
            claim.vertices[e] = (pa + t * (pb - pa)).cast<float>();
            dist[e]           = d;
        }
    });
    claim.indices.resize(tris.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, tris.size()), [&](const tbb::blocked_range<size_t>& r) {
        for (size_t f = r.begin(); f < r.end(); ++f)
            for (int q = 0; q < 3; ++q)
                claim.indices[f][q] = int(std::lower_bound(edges.begin(), edges.end(), tris[f][q]) - edges.begin());
    });
    tris  = std::vector<Tri>();
    edges = std::vector<uint64_t>();

    if (canceled())
        return stop();

    // ---- D23 (a): a finer voxel near the skin.
    double fine = h;
    // (Not below 0.05 mm: a tenth of a nozzle width is the target, D23.)
    for (int round = 0; round < params.skin_refine && fine * 0.5 >= 0.05 - 1e-9; ++round) {
        // The band narrows each round: the seam needs the fine voxel, the face beside it does not.
        ps_refine_near_skin(claim, dist, field, (round == 0 ? 1. : 0.5) * h);
        fine *= 0.5;
    }
    st.near_skin_voxel = fine;
    st.mesh_s          = ps_secs_since(t2);
    if (canceled())
        return stop();

    // ---- S2: pinned Taubin smoothing.
    const auto t3     = PsClock::now();
    const int  passes = int(std::lround(std::clamp(params.smoothing, 0., 1.) * 20.));
    // Weights by the distance to the skin: 0 up to `pin`, 1 from `full` (linear, or smoothstep), and a triangle
    // touching the pin band pins all three corners: one moving corner would move the seam.
    auto weights = [&](double pin, double full, bool smooth_ramp) {
        std::vector<float> w(claim.vertices.size());
        for (size_t v = 0; v < w.size(); ++v) {
            double x = std::clamp((double(dist[v]) - pin) / std::max(1e-9, full - pin), 0., 1.);
            if (smooth_ramp)
                x = x * x * (3. - 2. * x);
            w[v] = float(x);
        }
        std::vector<uint8_t> pinned(claim.vertices.size(), 0);
        for (const Vec3i32& t : claim.indices)
            if (dist[size_t(t[0])] < pin || dist[size_t(t[1])] < pin || dist[size_t(t[2])] < pin)
                pinned[size_t(t[0])] = pinned[size_t(t[1])] = pinned[size_t(t[2])] = 1;
        for (size_t v = 0; v < w.size(); ++v)
            if (pinned[v])
                w[v] = 0.f;
        return w;
    };
    if (passes > 0) {
        // R1: everything within 1.5 voxels of the skin pinned, full weight from 3 voxels.
        std::vector<float> w = weights(1.5 * h, 3. * h, false);
        if (skin_s > 0.) {
            // R2 (owner 2026-11-27: "a bit rough around the skin selection ... too exact on skin depth / triangle
            // following"): only a thin seam band is pinned (two near-skin voxels, at least 0.1 mm), and the wall reaches
            // full weight close to the skin: at 0.5 mm at full strength, at 3 voxels (R1's) towards 0. Measured on the
            // owner's figure, the face 0.3-2 mm from the skin went from 20-25 to 13-17 degrees (tests/ harness).
            const double pin_s = params.skin_pin > 0. ? params.skin_pin : std::max(2. * fine, 0.1);
            const double ramp  = params.skin_ramp > 0. ? params.skin_ramp :
                                                         std::max(pin_s + 0.05, 0.5 + (3. * h - 0.5) * (1. - skin_s) * (1. - skin_s));
            std::vector<float> w2 = weights(pin_s, std::max(ramp, pin_s + 1e-3), true);
            ps_taubin(claim, w2, passes);
            if (canceled())
                return stop();
            // The wall next to the skin was refined to the fine voxel, where Taubin reaches about sqrt(passes) edges:
            // extra passes there only (fading out over a voxel past the ramp) give it the reach in mm.
            for (size_t v = 0; v < w2.size(); ++v)
                w2[v] = float(double(w2[v]) * std::clamp((ramp + h - double(dist[v])) / h, 0., 1.));
            ps_taubin(claim, w2, params.skin_extra_passes >= 0 ? params.skin_extra_passes : int(std::lround(40. * skin_s)));
        } else
            ps_taubin(claim, w, passes);
    }
    st.smooth_s = ps_secs_since(t3);
    if (canceled())
        return stop();
    st.closure = closure_added;

    if (its_volume(claim) < 0.)
        its_flip_triangles(claim);
    st.triangles = claim.indices.size();
    st.queries   = queries.load();
    out.mesh     = std::move(claim);
    BOOST_LOG_TRIVIAL(info) << "Paint split claim: voxel " << st.voxel << " mm (near the skin " << st.near_skin_voxel << " mm), "
                            << st.cells << " cells (" << closure_added << " from the closure pass), " << st.samples << " samples, " << st.queries << " distance queries, "
                            << st.triangles << " triangles" << (st.complement ? " (complement)" : "") << "; setup " << st.setup_s
                            << " s, field " << st.field_s << " s, mesh " << st.mesh_s << " s, smooth " << st.smooth_s << " s";
    return out;
}


// R7e Shell (the owner's psr7b hand test, 2026-12-04: the field's walls stayed ragged in creases at low Taper, leaned into
// the foot at 0 % Out, and Depth 0.2 left "cut noise"). The walls are no longer a field's zero set: they are built from the
// paint line itself and cut with booleans.
//   Floor   the field claims what lies within Depth under the selection (PsField::plain), nothing about walls.
//   Walls   per paint loop, a ruled surface from the line along the selection's inward normal (averaged within a radius of
//           the line and smoothed along it), leaning by atan(Taper) into the piece or out of it, Depth / cos long (its foot
//           Depth under the skin), and a little past the skin outward (along both skins' mean normal, so it leaves a crease
//           cleanly). It is solid: a blade, thick towards the rest, that takes everything on the rest's side of the wall the
//           floor reached (made of one convex hull per segment, so a converging or folding sweep still unites cleanly).
//   Cores   the material behind the floor, closed by the walls and, for a loop that goes round the part (a leg, an arm),
//           a cap from the walls' feet to where their rulings meet. A core whose surface lies mostly on the floor (a leg
//           painted all round) joins the piece whole; one the rest of the part bounds stays.
// The claim is then floor - blades + the joined cores. Its facets are tagged: Show cut draws the walls and caps only.
inline manifold::vec3 ps_mv(const Vec3d& v) { return manifold::vec3(v.x(), v.y(), v.z()); }

// Facets by centroid in a uniform grid, for the normals and the sides near a point of the paint line.
class PsFacetGrid
{
public:
    PsFacetGrid(const indexed_triangle_set& its, double cell) : m_cell(cell)
    {
        m_items.reserve(its.indices.size());
        for (const Vec3i32& t : its.indices) {
            const Vec3d a = its.vertices[t[0]].cast<double>(), b = its.vertices[t[1]].cast<double>(), c = its.vertices[t[2]].cast<double>();
            const Vec3d an = 0.5 * (b - a).cross(c - a);
            const double ar = an.norm();
            if (!(ar > 0.))
                continue;
            const Vec3d g = (a + b + c) / 3.;
            m_cells[key(g)].push_back(m_items.size());
            m_items.push_back({ g, an, ar });
        }
    }
    // Area-weighted normal sum, area-weighted centroid sum and area within r of p.
    void gather(const Vec3d& p, double r, Vec3d& an, Vec3d& ga, double& area) const
    {
        an.setZero(), ga.setZero(), area = 0.;
        const int n = int(std::ceil(r / m_cell));
        const int i0 = int(std::floor(p.x() / m_cell)), j0 = int(std::floor(p.y() / m_cell)), k0 = int(std::floor(p.z() / m_cell));
        for (int i = i0 - n; i <= i0 + n; ++i)
            for (int j = j0 - n; j <= j0 + n; ++j)
                for (int k = k0 - n; k <= k0 + n; ++k) {
                    auto it = m_cells.find(pack(i, j, k));
                    if (it == m_cells.end())
                        continue;
                    for (size_t id : it->second) {
                        const Item& f = m_items[id];
                        if ((f.g - p).squaredNorm() > r * r)
                            continue;
                        an += f.an, ga += f.ar * f.g, area += f.ar;
                    }
                }
    }

private:
    struct Item
    {
        Vec3d  g, an;
        double ar;
    };
    static int64_t pack(int i, int j, int k)
    {
        return ((int64_t(i) + (1 << 20)) << 42) | ((int64_t(j) + (1 << 20)) << 21) | (int64_t(k) + (1 << 20));
    }
    int64_t key(const Vec3d& p) const
    {
        return pack(int(std::floor(p.x() / m_cell)), int(std::floor(p.y() / m_cell)), int(std::floor(p.z() / m_cell)));
    }
    double                                       m_cell;
    std::vector<Item>                            m_items;
    std::unordered_map<int64_t, std::vector<size_t>> m_cells;
};

// One loop's wall, per sample of the paint line.
struct PsWallLoop
{
    std::vector<Vec3d>  b;      // on the paint line
    std::vector<Vec3d>  d;      // the ruling into the part (leaned)
    std::vector<Vec3d>  m;      // across the ruling, towards the rest (the blade's thickness at the ruling's foot)
    std::vector<Vec3d>  m0;     // along the skin, towards the rest (the blade's thickness on the paint line)
    std::vector<Vec3d>  o;      // the ruling's continuation outside the skin (both skins' mean normal)
    std::vector<Vec3d>  mo;     // across that, towards the rest
    std::vector<double> len;    // the ruling's length into the part
    std::vector<double> thick;  // the blade's thickness
    std::vector<double> ext;    // the length outside the skin
    std::vector<double> back;   // the blade's reach back out of the skin along the ruling
    std::vector<double> ov;     // how far the floor may run past the wall (into the blade)
    std::vector<Vec3d>  d0;     // the square ruling (no lean)
    std::vector<double> len_floor; // the ruling's length for the floor (Depth's; len may run on to Key depth)
    bool                key{ false }; // R7h: a loop round the part with a Key depth band (its cap is the flat top)
};

// The paint line resampled: consecutive points at least `min_step` apart unless the line turns (a dropped point would
// lie more than `tol` off the chord), so the wall's top edge stays on the line.
std::vector<Vec3d> ps_wall_line(const PaintSplitLoop& loop, double min_step, double tol)
{
    std::vector<Vec3d> out;
    const size_t       n = loop.pts.size();
    if (n < 3)
        return out;
    out.push_back(loop.pts[0].pos);
    for (size_t k = 1; k < n; ++k) {
        const Vec3d& p    = loop.pts[k].pos;
        const Vec3d& next = loop.pts[(k + 1) % n].pos;
        const Vec3d& last = out.back();
        if ((p - last).norm() < 1e-6)
            continue;
        bool keep = (p - last).norm() >= min_step;
        if (!keep) {
            const Vec3d  ab = next - last;
            const double l2 = ab.squaredNorm();
            const double t  = l2 > 0. ? std::clamp((p - last).dot(ab) / l2, 0., 1.) : 0.;
            keep            = (p - (last + t * ab)).norm() > tol;
        }
        if (keep)
            out.push_back(p);
    }
    while (out.size() > 3 && (out.back() - out.front()).norm() < 0.5 * min_step)
        out.pop_back();
    return out;
}

// Gaussian-like smoothing of per-sample vectors along a closed loop by arc length (window w).
std::vector<Vec3d> ps_smooth_along(const std::vector<Vec3d>& pts, const std::vector<Vec3d>& v, double w)
{
    const size_t n = pts.size();
    std::vector<double> s(n + 1, 0.);
    for (size_t i = 0; i < n; ++i)
        s[i + 1] = s[i] + (pts[(i + 1) % n] - pts[i]).norm();
    const double L = s[n];
    std::vector<Vec3d> out(n, Vec3d::Zero());
    if (w <= 0. || L <= 0.)
        return v;
    for (size_t i = 0; i < n; ++i) {
        Vec3d acc = v[i];
        double wsum = 1.;
        for (int dir : { -1, 1 }) {
            for (size_t k = 1; k < n; ++k) {
                const size_t j  = dir > 0 ? (i + k) % n : (i + n - k % n) % n;
                double       ds = dir > 0 ? s[j] - s[i] : s[i] - s[j];
                if (ds < 0.)
                    ds += L;
                if (ds > w || 2. * ds > L)
                    break;
                const double wt = 1. - ds / w;
                acc += wt * v[j], wsum += wt;
            }
        }
        out[i] = acc / wsum;
    }
    return out;
}

// R7f (the owner's psr7c hand test, 2026-12-05: at the foot in the sack the cut went into the sack whether the lean was In or
// Out). A loop round the part whose feet are not star-shaped round the apex gets the projected cap: the feet's polygon
// triangulated and lifted back to the feet. That triangulation has no vertex inside the loop, so the cap was the feet's
// flat (ruled) span at every taper; only the walls leaned, and at a small Depth they are a fraction of a millimetre long.
// The fan cap (star-shaped feet) has always had its apex pushed along the lean.
// This gives the projected cap a roof: points inside the polygon (a grid, kept clear of its edges), the polygon
// re-triangulated with them, each lifted from the flat cap (interpolated on the feet's own triangulation, so the 0 % cap
// is unchanged underneath) by tan(lean) x its distance from the loop, lightly smoothed, towards `toward` (the selection
// for In, the rest for Out) and at most half way to the part's far skin. Offsets along the projection direction keep the
// cap a graph over the plane, so it still cannot cross itself. `poly` is counter-clockwise, `feet` its points' 3D feet,
// `tri` its triangulation (indices into `poly`). Returns false (the flat cap stays) when there is no room for a point.
bool ps_cap_roof(const Polygon& poly, const std::vector<Vec3d>& feet, const Triangulation::Indices& tri, const Vec3d& toward, double tan_t,
                 const AABBMesh& part, std::vector<Vec3d>& inner, Triangulation::Indices& tri_out)
{
    inner.clear();
    tri_out.clear();
    const size_t n = poly.points.size();
    if (n < 3 || feet.size() != n || tri.empty() || !(tan_t > 0.))
        return false;
    const double a = poly.area();
    if (!(a > 0.))
        return false;
    const double area_mm = a * SCALING_FACTOR * SCALING_FACTOR;
    const double s_mm    = std::clamp(std::sqrt(area_mm) / 30., 0.4, 3.);
    const double s       = scale_(s_mm);
    const BoundingBox bb = poly.bounding_box();
    std::vector<Vec2d> pts(n);
    for (size_t k = 0; k < n; ++k)
        pts[k] = poly.points[k].cast<double>();
    // Distance (scaled) from q to the loop.
    auto dist_to_loop = [&pts, n](const Vec2d& q) {
        double best = std::numeric_limits<double>::max();
        for (size_t k = 0; k < n; ++k) {
            const Vec2d& a0 = pts[k];
            const Vec2d  ab = pts[(k + 1) % n] - a0;
            const double l2 = ab.squaredNorm();
            const double t  = l2 > 0. ? std::clamp((q - a0).dot(ab) / l2, 0., 1.) : 0.;
            best            = std::min(best, (q - (a0 + t * ab)).squaredNorm());
        }
        return std::sqrt(best);
    };
    // The containing triangle of the flat cap, barycentric (q inside the polygon lies in one of them).
    std::vector<BoundingBox> tbox(tri.size());
    for (size_t f = 0; f < tri.size(); ++f) {
        tbox[f] = BoundingBox(poly.points[tri[f][0]], poly.points[tri[f][0]]);
        tbox[f].merge(poly.points[tri[f][1]]);
        tbox[f].merge(poly.points[tri[f][2]]);
    }
    auto base_of = [&](const Point& qp, Vec3d& out) {
        const Vec2d q = qp.cast<double>();
        for (size_t f = 0; f < tri.size(); ++f) {
            if (!tbox[f].contains(qp))
                continue;
            const Vec2d& A = pts[tri[f][0]];
            const Vec2d& B = pts[tri[f][1]];
            const Vec2d& C = pts[tri[f][2]];
            const double den = cross2(Vec2d(B - A), Vec2d(C - A));
            if (std::abs(den) <= 0.)
                continue;
            const double l1 = cross2(Vec2d(q - A), Vec2d(C - A)) / den, l2 = cross2(Vec2d(B - A), Vec2d(q - A)) / den, l0 = 1. - l1 - l2;
            const double eps = -1e-9;
            if (l0 < eps || l1 < eps || l2 < eps)
                continue;
            out = l0 * feet[tri[f][0]] + l1 * feet[tri[f][1]] + l2 * feet[tri[f][2]];
            return true;
        }
        return false;
    };
    Points              all = poly.points;
    std::vector<double> d_mm;
    std::vector<Vec3d>  base;
    const coord_t x0 = bb.min.x(), y0 = bb.min.y();
    const int     nx = int(double(bb.max.x() - x0) / s), ny = int(double(bb.max.y() - y0) / s);
    if (int64_t(nx + 1) * int64_t(ny + 1) > 200000)
        return false;
    for (int j = 0; j <= ny; ++j)
        for (int i = 0; i <= nx; ++i) {
            const Point q(x0 + coord_t((double(i) + 0.5) * s), y0 + coord_t((double(j) + 0.5) * s));
            if (!poly.contains(q))
                continue;
            const double d = dist_to_loop(q.cast<double>());
            if (d < 0.5 * s)
                continue;
            Vec3d b;
            if (!base_of(q, b))
                continue;
            all.push_back(q), d_mm.push_back(unscale<double>(d)), base.push_back(b);
        }
    if (base.empty())
        return false;
    Triangulation::HalfEdges edges;
    edges.reserve(n);
    for (size_t k = 0; k < n; ++k)
        edges.emplace_back(uint32_t(k == 0 ? n - 1 : k - 1), uint32_t(k));
    std::sort(edges.begin(), edges.end());
    tri_out = Triangulation::triangulate(all, edges);
    double ta = 0.;
    for (const Vec3i32& t : tri_out)
        ta += 0.5 * cross2(Vec2d((all[t[1]] - all[t[0]]).cast<double>()), Vec2d((all[t[2]] - all[t[0]]).cast<double>()));
    if (tri_out.empty() || std::abs(ta - a) > 1e-6 * a) {
        tri_out.clear();
        return false;
    }
    // Heights: the lean's slope over the distance from the loop, its ridges (the polygon's medial axis) rounded a little
    // by a few relaxation passes with the loop held at 0.
    const size_t        m = base.size();
    std::vector<double> h(m);
    for (size_t k = 0; k < m; ++k)
        h[k] = tan_t * d_mm[k];
    std::vector<std::vector<uint32_t>> nb(m);
    for (const Vec3i32& t : tri_out)
        for (int e = 0; e < 3; ++e) {
            const int u = t[e], v = t[(e + 1) % 3];
            if (u >= int(n))
                nb[size_t(u) - n].push_back(uint32_t(v));
            if (v >= int(n))
                nb[size_t(v) - n].push_back(uint32_t(u));
        }
    for (int pass = 0; pass < 8; ++pass) {
        std::vector<double> hn = h;
        for (size_t k = 0; k < m; ++k) {
            if (nb[k].empty())
                continue;
            double acc = 0.;
            for (uint32_t v : nb[k])
                acc += v >= n ? h[v - n] : 0.;
            hn[k] = 0.5 * h[k] + 0.5 * acc / double(nb[k].size());
        }
        h.swap(hn);
    }
    inner.resize(m);
    for (size_t k = 0; k < m; ++k) {
        double hk = h[k];
        // Not through the far side of the part (a flat foot under a wide loop).
        const auto hit = part.query_ray_hit(base[k], toward);
        if (hit.is_hit())
            hk = std::min(hk, 0.5 * hit.distance());
        inner[k] = base[k] + std::max(0., hk) * toward;
    }
    return true;
}

// ------------------------------------------------------------------------------------------------ membrane cap (option C)
// tests/design_paint_split_cutter_solid.md section 15, PaintSplitSkinParams::membrane. The P0 membrane (section 3.2) built
// on R7h's walls' feet instead of on the paint line: the walls part the limb and leave the skin as R7h's do; the membrane
// only closes them. A graph over the feet's plane, so the prism cannot cross itself.

void ps_dump_obj(const std::string& path, const indexed_triangle_set& its)
{
    std::ofstream f(path);
    for (const Vec3f& v : its.vertices)
        f << "v " << v.x() << " " << v.y() << " " << v.z() << "\n";
    for (const Vec3i32& t : its.indices)
        f << "f " << t[0] + 1 << " " << t[1] + 1 << " " << t[2] + 1 << "\n";
}

void ps_dump_line(const std::string& path, const std::vector<Vec3d>& pts)
{
    std::ofstream f(path);
    for (const Vec3d& p : pts)
        f << "v " << p.x() << " " << p.y() << " " << p.z() << "\n";
    f << "l";
    for (size_t i = 0; i <= pts.size(); ++i)
        f << " " << (i % pts.size()) + 1;
    f << "\n";
}

struct PsMemCap
{
    bool                 ok{ false };
    indexed_triangle_set mesh;
    std::vector<Vec3d>   rim_mid;        // the prism's outer contour at mid-thickness (rim in material)
    std::vector<Vec3d>   rim;            // the cap's rim (the feet, smoothed when they had to be)
    std::string          note;
    double               wrong{ 0. }, tested{ 0. }; // one-side test: selected skin on the rest's side of the cap / tested (mm2)
    int                  taubin{ 0 };    // passes the rim needed (0: the feet as they are)
    size_t               raw_cross{ 0 }; // the raw feet's self-crossings on their best-fit plane
    double               rim_dev{ 0. };  // the rim's largest move off the feet (mm)
    double               skirt{ 0. };
    double               secs{ 0. };
    size_t               untangled{ 0 };    // rim points R7h's untangle dropped
    double               untangle_over{ 0. }; // the largest untangle refused for its size (mm), on any plane
    bool                 one_side_in{ false }; // the one-side test ran on the skin inside the rim (a small cap)
    double               untangle_dev{ 0. }; // the dropped feet's furthest distance from the kept rim (mm)
};

double ps_mem_cross(const Vec2d& a, const Vec2d& b) { return a.x() * b.y() - a.y() * b.x(); }

// Self-crossings of a closed 2D polygon (non-adjacent segments), bucketed.
size_t ps_mem_crossings(const std::vector<Vec2d>& g)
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
    auto seg_cross = [](const Vec2d& a, const Vec2d& b, const Vec2d& c, const Vec2d& d) {
        const double d1 = ps_mem_cross(b - a, c - a), d2 = ps_mem_cross(b - a, d - a), d3 = ps_mem_cross(d - c, a - c), d4 = ps_mem_cross(d - c, b - c);
        // Touching counts too: the triangulation wants a strictly simple polygon.
        if (d1 * d2 > 0. || d3 * d4 > 0.)
            return false;
        if (d1 == 0. && d2 == 0.) // collinear: overlapping boxes
            return std::max(a.x(), b.x()) >= std::min(c.x(), d.x()) && std::max(c.x(), d.x()) >= std::min(a.x(), b.x()) &&
                   std::max(a.y(), b.y()) >= std::min(c.y(), d.y()) && std::max(c.y(), d.y()) >= std::min(a.y(), b.y());
        return true;
    };
    std::vector<std::pair<size_t, size_t>> hits;
    for (const auto& [k, segs] : buckets)
        for (size_t x = 0; x < segs.size(); ++x)
            for (size_t y = x + 1; y < segs.size(); ++y) {
                const size_t i = std::min(segs[x], segs[y]), j = std::max(segs[x], segs[y]);
                if (i == j || j == i + 1 || (i == 0 && j == n - 1))
                    continue;
                if (seg_cross(g[i], g[(i + 1) % n], g[j], g[(j + 1) % n]))
                    hits.emplace_back(i, j);
            }
    std::sort(hits.begin(), hits.end());
    return size_t(std::unique(hits.begin(), hits.end()) - hits.begin());
}

// R7h's untangle on a closed 2D polygon: drop the short run between two crossing edges (both edges' inner vertices,
// at most min(40, n / 4) of them), until none is left or the loop is down to 12 points. Returns the kept indices.
std::vector<size_t> ps_mem_untangle(const std::vector<Vec2d>& g0)
{
    std::vector<Vec2d>  g = g0;
    std::vector<size_t> idx(g0.size());
    for (size_t i = 0; i < idx.size(); ++i)
        idx[i] = i;
    auto seg_cross = [](const Vec2d& a, const Vec2d& b, const Vec2d& c, const Vec2d& d) {
        const double d1 = ps_mem_cross(b - a, c - a), d2 = ps_mem_cross(b - a, d - a), d3 = ps_mem_cross(d - c, a - c), d4 = ps_mem_cross(d - c, b - c);
        if (d1 * d2 > 0. || d3 * d4 > 0.)
            return false;
        if (d1 == 0. && d2 == 0.)
            return std::max(a.x(), b.x()) >= std::min(c.x(), d.x()) && std::max(c.x(), d.x()) >= std::min(a.x(), b.x()) &&
                   std::max(a.y(), b.y()) >= std::min(c.y(), d.y()) && std::max(c.y(), d.y()) >= std::min(a.y(), b.y());
        return true;
    };
    for (bool again = true; again && g.size() > 12;) {
        again          = false;
        const size_t m = g.size();
        for (size_t i = 0; i < m && !again; ++i)
            for (size_t k = 2; k <= std::min<size_t>(40, m / 4) && !again; ++k) {
                const size_t j = (i + k) % m;
                if (!seg_cross(g[i], g[(i + 1) % m], g[j], g[(j + 1) % m]))
                    continue;
                std::vector<Vec2d>  ng;
                std::vector<size_t> ni;
                for (size_t q = 0; q < m; ++q)
                    if ((q + m - i - 1) % m >= k)
                        ng.push_back(g[q]), ni.push_back(idx[q]);
                g = std::move(ng), idx = std::move(ni);
                again = true;
            }
    }
    return idx;
}

// The kept loop's chords: the dropped points' furthest distance from the chord that replaced them (3D, mm).
double ps_mem_untangle_dev(const std::vector<Vec3d>& P, const std::vector<size_t>& keep)
{
    const size_t m   = P.size();
    double       dev = 0.;
    if (keep.size() < 2 || keep.size() == m)
        return 0.;
    for (size_t a = 0; a < keep.size(); ++a) {
        const size_t i0 = keep[a], i1 = keep[(a + 1) % keep.size()];
        const Vec3d  A = P[i0], AB = P[i1] - P[i0];
        for (size_t q = (i0 + 1) % m; q != i1; q = (q + 1) % m) {
            const double t = AB.squaredNorm() > 0. ? std::clamp((P[q] - A).dot(AB) / AB.squaredNorm(), 0., 1.) : 0.;
            dev            = std::max(dev, (P[q] - (A + t * AB)).norm());
        }
    }
    return dev;
}

// 2D distance from q to the closed polygon g; the nearest point's segment and parameter.
double ps_mem_dist(const Vec2d& q, const std::vector<Vec2d>& g, size_t* seg, double* tpar)
{
    double       best = std::numeric_limits<double>::max(), tb = 0.;
    size_t       sb   = 0;
    const size_t n    = g.size();
    for (size_t i = 0; i < n; ++i) {
        const Vec2d& a  = g[i];
        const Vec2d  ab = g[(i + 1) % n] - a;
        const double l2 = ab.squaredNorm();
        const double t  = l2 > 0. ? std::clamp((q - a).dot(ab) / l2, 0., 1.) : 0.;
        const double d  = (q - (a + t * ab)).squaredNorm();
        if (d < best)
            best = d, sb = i, tb = t;
    }
    if (seg != nullptr)
        *seg = sb;
    if (tpar != nullptr)
        *tpar = tb;
    return std::sqrt(best);
}

bool ps_mem_inside(const Vec2d& q, const std::vector<Vec2d>& g)
{
    bool         in = false;
    const size_t n  = g.size();
    for (size_t i = 0, j = n - 1; i < n; j = i++)
        if ((g[i].y() > q.y()) != (g[j].y() > q.y()) && q.x() < (g[j].x() - g[i].x()) * (q.y() - g[i].y()) / (g[j].y() - g[i].y()) + g[i].x())
            in = !in;
    return in;
}

double ps_mem_smin(double a, double b, double k)
{
    if (k <= 0.)
        return std::min(a, b);
    const double h = std::max(k - std::abs(a - b), 0.) / k;
    return std::min(a, b) - h * h * k * 0.25;
}

Triangulation::Indices ps_mem_cdt(const Points& pts, const std::vector<std::vector<uint32_t>>& rings)
{
    Triangulation::HalfEdges he;
    for (const std::vector<uint32_t>& r : rings)
        for (size_t i = 0; i < r.size(); ++i)
            he.emplace_back(r[i], r[(i + 1) % r.size()]);
    std::sort(he.begin(), he.end());
    he.erase(std::unique(he.begin(), he.end()), he.end());
    return Triangulation::triangulate(pts, he);
}

// The membrane cap of one capped loop: `toward_rest` = the sum of the walls' m (R7h's `up`), `axis` = the direction most
// across the square rulings, s = +1 In / -1 Out, key = Key depth (0 = Full). `line` = the paint line ribbon, `S` = the
// selected skin, `excl` = the one-side test skips skin this near the paint line (the walls' band).
PsMemCap ps_membrane_cap(const PsWallLoop& wl, const Vec3d& toward_rest, const Vec3d& axis, double tan_t, double s, double key,
                         const PaintSplitSkinParams::MembraneCap& mc, const AABBMesh& part, const AABBMesh& line,
                         const indexed_triangle_set& S, double excl)
{
    PsMemCap   out;
    const auto t0   = PsClock::now();
    auto       done = [&out, &t0](const std::string& why) {
        out.ok   = false;
        out.note = why;
        out.secs = ps_secs_since(t0);
        return out;
    };
    const size_t n = wl.b.size();
    if (n < 4)
        return done("too few samples");
    // ---- The feet, resampled at 0.5 mm along themselves (carrying the paint line point of each).
    std::vector<Vec3d>  F0(n);
    std::vector<double> sl(n + 1, 0.);
    for (size_t i = 0; i < n; ++i)
        F0[i] = wl.b[i] + wl.len[i] * wl.d[i];
    for (size_t i = 0; i < n; ++i)
        sl[i + 1] = sl[i] + (F0[(i + 1) % n] - F0[i]).norm();
    const double L = sl[n];
    if (!(L > 2.))
        return done("the feet collapse");
    size_t             m = std::max<size_t>(12, size_t(std::round(L / 0.5)));
    std::vector<Vec3d> F(m), Bp(m);
    {
        size_t j = 0;
        for (size_t k = 0; k < m; ++k) {
            const double t = L * double(k) / double(m);
            while (j + 1 < n && sl[j + 1] < t)
                ++j;
            const double seg = sl[j + 1] - sl[j];
            const double a   = seg > 0. ? (t - sl[j]) / seg : 0.;
            F[k]             = F0[j] + a * (F0[(j + 1) % n] - F0[j]);
            Bp[k]            = wl.b[j] + a * (wl.b[(j + 1) % n] - wl.b[j]);
        }
    }
    // ---- A plane the rim projects simply onto: the best fit, the loop's axis, the other two principal planes.
    Vec3d               c = Vec3d::Zero(), nn = Vec3d::UnitZ(), u = Vec3d::UnitX(), w = Vec3d::UnitY();
    std::vector<Vec2d>  G;
    std::vector<double> Z;
    std::string         plane;
    std::vector<size_t> keep; // R7h's untangle: the rim points kept (empty = all)
    auto try_planes = [&](const std::vector<Vec3d>& P, bool record, bool untangle) {
        Vec3d cen = Vec3d::Zero();
        for (const Vec3d& p : P)
            cen += p;
        cen /= double(P.size());
        Eigen::Matrix3d cov = Eigen::Matrix3d::Zero();
        for (const Vec3d& p : P)
            cov += (p - cen) * (p - cen).transpose();
        Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> es(cov);
        const std::pair<const char*, Vec3d> cands[4] = { { "pca", Vec3d(es.eigenvectors().col(0)) }, { "axis", axis },
                                                          { "pca1", Vec3d(es.eigenvectors().col(1)) }, { "pca2", Vec3d(es.eigenvectors().col(2)) } };
        for (int k = 0; k < 4; ++k) {
            Vec3d nk = cands[k].second;
            if (nk.squaredNorm() < 1e-12)
                continue;
            nk.normalize();
            if (nk.dot(toward_rest) > 0.)
                nk = -nk; // into the piece
            const Vec3d         uk = (std::abs(nk.x()) < 0.9 ? Vec3d::UnitX() : Vec3d::UnitY()).cross(nk).normalized();
            const Vec3d         wk = nk.cross(uk);
            std::vector<Vec2d>  g;
            std::vector<double> z;
            for (const Vec3d& p : P) {
                const Vec3d d = p - cen;
                g.emplace_back(d.dot(uk), d.dot(wk));
                z.push_back(d.dot(nk));
            }
            size_t x = ps_mem_crossings(g);
            if (record && k == 0)
                out.raw_cross = x;
            std::vector<size_t> kk;
            double              kdev = 0.;
            if (untangle && x > 0) {
                kk   = ps_mem_untangle(g);
                kdev = ps_mem_untangle_dev(P, kk);
                if (kdev > mc.untangle_max) {
                    // A big loop is not the feet's zigzag: the cap would leave the walls' ends uncovered over it.
                    out.untangle_over = std::max(out.untangle_over, kdev);
                    continue;
                }
                std::vector<Vec2d>  g2;
                std::vector<double> z2;
                for (size_t q : kk)
                    g2.push_back(g[q]), z2.push_back(z[q]);
                g.swap(g2), z.swap(z2);
                x = ps_mem_crossings(g);
            }
            double a = 0.;
            for (size_t i = 0; i < g.size(); ++i)
                a += ps_mem_cross(g[i], g[(i + 1) % g.size()]);
            if (x == 0 && std::abs(a) > 1e-6) {
                c = cen, nn = nk, u = uk, w = wk, G = std::move(g), Z = std::move(z), plane = cands[k].first;
                keep = std::move(kk);
                if (!keep.empty())
                    plane += "+untangle", out.untangle_dev = kdev;
                return true;
            }
        }
        return false;
    };
    std::vector<Vec3d> R = F;
    bool               found = try_planes(F, true, false);
    if (!found && mc.untangle && try_planes(F, false, true)) {
        // R7h's untangle: drop the feet's small zigzag loops from the rim. The dropped feet still bound the skirt
        // (rim_dev below), so it reaches back over them.
        found = true;
        std::vector<Vec3d> F2, B2;
        for (size_t q : keep)
            F2.push_back(F[q]), B2.push_back(Bp[q]);
        out.untangled = m - keep.size();
        F.swap(F2), Bp.swap(B2);
        m = F.size();
        R = F;
    }
    if (!found && mc.taubin > 0) {
        // Only when needed: the feet zigzag where the rulings' lengths step. The rim is smoothed, the walls are not; the
        // skirt is widened to reach back over the move.
        std::vector<Vec3d> P = F, Q(m);
        int                passes = 0;
        for (int target : { 6, 20, 60 }) {
            target = std::min(target, mc.taubin);
            for (; passes < target; ++passes)
                for (const double f : { 0.5, -0.53 }) {
                    for (size_t i = 0; i < m; ++i)
                        Q[i] = P[i] + f * (0.5 * (P[(i + m - 1) % m] + P[(i + 1) % m]) - P[i]);
                    P.swap(Q);
                }
            for (size_t i = 0; i < m; ++i) {
                const Vec3d d = P[i] - F[i];
                if (d.norm() > 0.8 * mc.skirt)
                    P[i] = F[i] + d.normalized() * 0.8 * mc.skirt;
            }
            if (try_planes(P, false, mc.untangle)) {
                found = true;
                if (!keep.empty()) {
                    std::vector<Vec3d> F2, B2, P2;
                    for (size_t q : keep)
                        F2.push_back(F[q]), B2.push_back(Bp[q]), P2.push_back(P[q]);
                    out.untangled = m - keep.size();
                    F.swap(F2), Bp.swap(B2), P.swap(P2);
                    m = F.size();
                }
                R          = P;
                out.taubin = passes;
                break;
            }
            if (target >= mc.taubin)
                break;
        }
    }
    if (!found) {
        std::ostringstream os;
        os.setf(std::ios::fixed);
        os.precision(2);
        os << "the feet project simply onto no plane (" << out.raw_cross << " crossing(s) on the best fit";
        if (out.untangle_over > 0.)
            os << "; the untangle would drop loops " << out.untangle_over << " mm across, over " << mc.untangle_max << " mm";
        os << ")";
        return done(os.str());
    }
    {
        double a = 0.;
        for (size_t i = 0; i < m; ++i)
            a += ps_mem_cross(G[i], G[(i + 1) % m]);
        if (a < 0.) {
            std::reverse(G.begin(), G.end());
            std::reverse(Z.begin(), Z.end());
            std::reverse(R.begin(), R.end());
            std::reverse(Bp.begin(), Bp.end());
            std::reverse(F.begin(), F.end());
        }
    }
    out.rim = R;
    out.rim_dev = std::min(out.untangle_dev, mc.skirt);
    // The walls' reach in the plane (paint line to feet), per rim point; the rim's move off the feet.
    std::vector<double> reach(m);
    for (size_t i = 0; i < m; ++i) {
        Vec3d d = R[i] - Bp[i];
        d -= d.dot(nn) * nn;
        reach[i] = d.norm();
        Vec3d e  = R[i] - F[i];
        out.rim_dev = std::max(out.rim_dev, e.norm());
    }
    std::vector<double> rs = reach;
    std::nth_element(rs.begin(), rs.begin() + rs.size() / 2, rs.end());
    const double E = std::max(std::min(mc.skirt, 0.7 * rs[rs.size() / 2]), std::min(out.rim_dev + 0.2, mc.skirt));
    out.skirt      = E;
    if (!(E > 0.05))
        return done("no room for a skirt");
    // ---- Vertices: G (0..m-1), inner points, the skirt's outer contour O, skirt points.
    std::vector<Vec2d> V(G.begin(), G.end());
    BoundingBoxf       bb;
    for (const Vec2d& q : G)
        bb.merge(q);
    const double tol = 0.45 * mc.grid_fine;
    for (const bool fine : { true, false }) {
        const double hh = fine ? mc.grid_fine : mc.grid;
        if (!(hh > 0.01))
            continue;
        if (int64_t((bb.max.x() - bb.min.x()) / hh + 2) * int64_t((bb.max.y() - bb.min.y()) / hh + 2) > 4000000)
            return done("the cap is too large for its grid");
        for (double x = std::floor(bb.min.x() / hh) * hh; x <= bb.max.x(); x += hh)
            for (double y = std::floor(bb.min.y() / hh) * hh; y <= bb.max.y(); y += hh) {
                const Vec2d q(x, y);
                if (!ps_mem_inside(q, G))
                    continue;
                const double d = ps_mem_dist(q, G, nullptr, nullptr);
                if (fine ? (d < tol || d > mc.fine_band) : d <= mc.fine_band)
                    continue;
                V.push_back(q);
            }
    }
    const size_t n_in = V.size();
    Polygon      gpoly;
    for (const Vec2d& q : G)
        gpoly.points.emplace_back(coord_t(scale_(q.x())), coord_t(scale_(q.y())));
    const Polygons outs = offset(gpoly, float(scale_(E)), ClipperLib::jtRound, scale_(0.02));
    if (outs.empty())
        return done("the skirt's offset failed");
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
            a += ps_mem_cross(O[i], O[(i + 1) % O.size()]);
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
        const double hh = mc.grid_fine;
        for (double x = std::floor(ob.min.x() / hh) * hh; x <= ob.max.x(); x += hh)
            for (double y = std::floor(ob.min.y() / hh) * hh; y <= ob.max.y(); y += hh) {
                const Vec2d q(x, y);
                if (ps_mem_inside(q, G) || !ps_mem_inside(q, O))
                    continue;
                if (ps_mem_dist(q, G, nullptr, nullptr) < tol || ps_mem_dist(q, O, nullptr, nullptr) < tol)
                    continue;
                V.push_back(q);
            }
    }
    // ---- Triangulations: inside G, and the ring between O and G (G a hole), sharing G's vertices.
    auto to_pts = [](const std::vector<Vec2d>& v, const std::vector<size_t>& ids) {
        Points pts;
        for (size_t i : ids)
            pts.emplace_back(coord_t(scale_(v[i].x())), coord_t(scale_(v[i].y())));
        return pts;
    };
    std::vector<Vec3i32> tris;
    {
        std::vector<size_t> ids(n_in);
        std::iota(ids.begin(), ids.end(), size_t(0));
        std::vector<uint32_t> rim(m);
        std::iota(rim.begin(), rim.end(), uint32_t(0));
        for (const Vec3i32& f : ps_mem_cdt(to_pts(V, ids), { rim }))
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
            hole.push_back(uint32_t(nO + nS + (m - 1 - i)));
        for (const Vec3i32& f : ps_mem_cdt(to_pts(V, ids), { contour, hole }))
            tris.emplace_back(int(ids[size_t(f[0])]), int(ids[size_t(f[1])]), int(ids[size_t(f[2])]));
    }
    if (n_inner_tris == 0 || tris.size() == n_inner_tris)
        return done("the triangulation failed");
    for (Vec3i32& f : tris)
        if (ps_mem_cross(V[size_t(f[1])] - V[size_t(f[0])], V[size_t(f[2])] - V[size_t(f[0])]) < 0.)
            std::swap(f[1], f[2]);
    const size_t nv = V.size();
    // ---- The soap film b over G (cotangent Laplacian, the rim fixed at Z).
    std::vector<double> b(nv, 0.);
    for (size_t i = 0; i < m; ++i)
        b[i] = Z[i];
    if (n_in > m) {
        const size_t                        nu = n_in - m;
        std::vector<Eigen::Triplet<double>> trip;
        Eigen::VectorXd                     rhs = Eigen::VectorXd::Zero(Eigen::Index(nu));
        std::vector<double>                 diag(nu, 1e-9);
        for (size_t f = 0; f < n_inner_tris; ++f) {
            const Vec3i32& t = tris[f];
            for (int k = 0; k < 3; ++k) {
                const size_t a = size_t(t[k]), i = size_t(t[(k + 1) % 3]), j = size_t(t[(k + 2) % 3]);
                const Vec2d  e1 = V[i] - V[a], e2 = V[j] - V[a];
                const double cr = std::abs(ps_mem_cross(e1, e2));
                const double wt = std::max(1e-6, 0.5 * e1.dot(e2) / std::max(cr, 1e-12));
                for (const auto& [x, y] : { std::make_pair(i, j), std::make_pair(j, i) }) {
                    if (x < m)
                        continue;
                    diag[x - m] += wt;
                    if (y < m)
                        rhs(Eigen::Index(x - m)) += wt * Z[y];
                    else
                        trip.emplace_back(Eigen::Index(x - m), Eigen::Index(y - m), -wt);
                }
            }
        }
        for (size_t i = 0; i < nu; ++i)
            trip.emplace_back(Eigen::Index(i), Eigen::Index(i), diag[i]);
        Eigen::SparseMatrix<double> A{ Eigen::Index(nu), Eigen::Index(nu) };
        A.setFromTriplets(trip.begin(), trip.end());
        // libslic3r is MPL2-only (no SparseCholesky): the Laplacian is symmetric positive definite, conjugate gradients.
        Eigen::ConjugateGradient<Eigen::SparseMatrix<double>, Eigen::Lower | Eigen::Upper> solver;
        solver.setTolerance(1e-10);
        solver.setMaxIterations(20000);
        solver.compute(A);
        const Eigen::VectorXd x = solver.solve(rhs);
        if (solver.info() != Eigen::Success)
            return done("the soap film's solve failed");
        for (size_t i = 0; i < nu; ++i)
            b[m + i] = x(Eigen::Index(i));
    }
    // ---- Heights: the rest of the band (Key depth less the walls' reach) leaning by Taper, then flat; the skirt along the
    // walls' continuation, eps on the rest's side.
    std::vector<double> h(nv, 0.);
    for (size_t i = 0; i < nv; ++i) {
        size_t sg = 0;
        double tp = 0.;
        if (i < m) {
            h[i] = Z[i];
        } else if (i < n_in) {
            const double rho = ps_mem_dist(V[i], G, &sg, &tp);
            const double rn  = reach[sg] + tp * (reach[(sg + 1) % m] - reach[sg]);
            const double kp  = key > 0. ? std::max(0., ps_mem_smin(rho + rn, key, mc.smin) - std::min(rn, key)) : rho;
            double       hk  = tan_t * kp;
            if (hk > 0.) {
                // Not through the far side of the part (R7h's roof rule): at most half way to the skin along the lean.
                const Vec3d base = c + u * V[i].x() + w * V[i].y() + nn * b[i];
                const auto  hit  = part.query_ray_hit(base, s * nn);
                if (hit.is_hit())
                    hk = std::min(hk, 0.5 * hit.distance());
            }
            h[i] = b[i] + s * hk;
        } else {
            const double dd = ps_mem_dist(V[i], G, &sg, &tp);
            const double zr = Z[sg] + tp * (Z[(sg + 1) % m] - Z[sg]);
            h[i]            = zr - s * tan_t * dd - mc.eps;
        }
    }
    // ---- One side: the selected skin over or under the cap (away from the walls' band) lies on the piece's side of it.
    {
        // Point location by a 2 mm grid of the triangles' boxes.
        const double                                    cell = 2.;
        std::unordered_map<int64_t, std::vector<size_t>> tg;
        auto gk = [](int i, int j) { return int64_t(i + 1000000) * 2000003 + int64_t(j + 1000000); };
        for (size_t f = 0; f < tris.size(); ++f) {
            BoundingBoxf tb;
            for (int k = 0; k < 3; ++k)
                tb.merge(V[size_t(tris[f][k])]);
            for (int x = int(std::floor(tb.min.x() / cell)); x <= int(std::floor(tb.max.x() / cell)); ++x)
                for (int y = int(std::floor(tb.min.y() / cell)); y <= int(std::floor(tb.max.y() / cell)); ++y)
                    tg[gk(x, y)].push_back(f);
        }
        double area_g = 0.;
        for (size_t i = 0; i < m; ++i)
            area_g += 0.5 * ps_mem_cross(G[i], G[(i + 1) % m]);
        const double zlim = std::max(5., 0.5 * std::sqrt(std::abs(area_g)));
        // The walls' band is skipped. On a small cap (a toe, a finger) that band can be all the selection there is: then
        // the skin seen straight over or under the cap's inside (within the kept rim, 0.3 mm or more from the paint line)
        // is tested instead. The band's skin between the paint line and the feet lies beside the walls, not over the cap.
        double tested_in = 0., wrong_in = 0.;
        for (const Vec3i32& t : S.indices) {
            const Vec3d  p0 = S.vertices[t[0]].cast<double>(), p1 = S.vertices[t[1]].cast<double>(), p2 = S.vertices[t[2]].cast<double>();
            const Vec3d  g  = (p0 + p1 + p2) / 3.;
            const double a  = 0.5 * (p1 - p0).cross(p2 - p0).norm();
            const Vec3d  d  = g - c;
            const Vec2d  q(d.dot(u), d.dot(w));
            const double z  = d.dot(nn);
            auto         it = tg.find(gk(int(std::floor(q.x() / cell)), int(std::floor(q.y() / cell))));
            if (it == tg.end())
                continue;
            double hq    = 0.;
            bool   found_t = false;
            for (size_t f : it->second) {
                const Vec2d& A = V[size_t(tris[f][0])];
                const Vec2d& B = V[size_t(tris[f][1])];
                const Vec2d& C = V[size_t(tris[f][2])];
                const double den = ps_mem_cross(B - A, C - A);
                if (std::abs(den) < 1e-14)
                    continue;
                const double l1 = ps_mem_cross(q - A, C - A) / den, l2 = ps_mem_cross(B - A, q - A) / den, l0 = 1. - l1 - l2;
                if (l0 < -1e-9 || l1 < -1e-9 || l2 < -1e-9)
                    continue;
                hq      = l0 * h[size_t(tris[f][0])] + l1 * h[size_t(tris[f][1])] + l2 * h[size_t(tris[f][2])];
                found_t = true;
                break;
            }
            if (!found_t || std::abs(z - hq) > zlim)
                continue;
            const double d2 = line.squared_distance(g);
            if (d2 >= excl * excl) {
                out.tested += a;
                if (z < hq - 0.1)
                    out.wrong += a;
            } else if (d2 >= 0.09 && ps_mem_inside(q, G)) {
                tested_in += a;
                if (z < hq - 0.1)
                    wrong_in += a;
            }
        }
        if (!(out.tested > 0.) && tested_in > 0.) {
            out.tested       = tested_in;
            out.wrong        = wrong_in;
            out.one_side_in  = true;
        }
    }
    // ---- The prism: top h (the piece's face), bottom h - thick (the rest's side), side quads round O.
    indexed_triangle_set& M = out.mesh;
    M.vertices.reserve(2 * nv);
    for (size_t i = 0; i < nv; ++i)
        M.vertices.push_back((c + u * V[i].x() + w * V[i].y() + nn * h[i]).cast<float>());
    for (size_t i = 0; i < nv; ++i)
        M.vertices.push_back((c + u * V[i].x() + w * V[i].y() + nn * (h[i] - mc.thick)).cast<float>());
    const int off = int(nv);
    for (const Vec3i32& f : tris) {
        M.indices.emplace_back(f[0], f[1], f[2]);
        M.indices.emplace_back(f[0] + off, f[2] + off, f[1] + off);
    }
    const size_t nO = s0 - o0;
    for (size_t k = 0; k < nO; ++k) {
        const int a = int(o0 + k), a2 = int(o0 + (k + 1) % nO);
        M.indices.emplace_back(a + off, a2 + off, a2);
        M.indices.emplace_back(a + off, a2, a);
        out.rim_mid.push_back(c + u * V[size_t(a)].x() + w * V[size_t(a)].y() + nn * (h[size_t(a)] - 0.5 * mc.thick));
    }
    double vol = 0.;
    for (const Vec3i32& t : M.indices)
        vol += M.vertices[t[0]].cast<double>().dot(M.vertices[t[1]].cast<double>().cross(M.vertices[t[2]].cast<double>()));
    if (vol < 0.)
        for (Vec3i32& t : M.indices)
            std::swap(t[1], t[2]);
    std::ostringstream os;
    os.setf(std::ios::fixed);
    os.precision(3);
    os << "plane " << plane << ", rim " << m << " pts, raw feet crossings " << out.raw_cross << ", untangled " << out.untangled << " pts ("
       << out.untangle_dev << " mm), rim Taubin " << out.taubin << " (moved "
       << out.rim_dev << " mm), skirt " << E << " mm, reach median " << rs[rs.size() / 2] << " mm, " << M.indices.size() << " tris";
    const double share = out.tested > 0. ? out.wrong / out.tested : 0.;
    os << ", one side: " << 100. * share << " % of " << out.tested << " mm2 on the rest's side" << (out.one_side_in ? " (inside the rim)" : "");
    if (out.tested >= 0.5 && share > mc.one_side_max) { // at least 0.5 mm2 seen: a speck is not evidence
        out.mesh.clear();
        out.rim_mid.clear();
        return done("selection on both sides of the cap (" + os.str() + ")");
    }
    out.ok   = true;
    out.note = os.str();
    out.secs = ps_secs_since(t0);
    return out;
}

PaintSplitClaim ps_shell_cutter(const indexed_triangle_set& mesh, const PaintSplitPart* part, const PaintSplitRegion& region, int comp,
                                const PaintSplitSkinParams& params)
{
    PaintSplitSkinParams sp = params;
    sp.style                = PaintSplitStyle::NearestSkin;
    sp.dense                = false;
    sp.allow_complement     = false;
    auto canceled = [&params]() { return params.cancel != nullptr && params.cancel->load(std::memory_order_relaxed); };
    auto stopped  = [](PaintSplitClaim c) {
        c.mesh.clear();
        c.wall.clear();
        c.stats.canceled = true;
        return c;
    };
    if (sp.depth <= 0.) {
        // Unlimited: the nearest skin with the Shell's tie rule (no floor, so no walls of Depth to build).
        const PsShellExtra plain;
        return ps_nearest_cutter(mesh, part, region, comp, sp, &plain);
    }
    const auto   t0      = PsClock::now();
    const double D       = sp.depth;
    const double theta   = paint_split_taper_angle(sp.taper_pct);
    const double cos_t   = std::cos(theta), sin_t = std::sin(theta), tan_t = std::tan(theta);
    // Leaning out needs a lean: at 0 % In and Out are the same wall.
    const bool   out_dir = sp.taper_out && sp.taper_pct > 0.;
    // How far the claimed floor may reach from the selection, the blade's thickness (it covers everything the floor
    // reached on the rest's side of the wall) and the ruling's length into the part (just past the floor).
    const double h0      = sp.voxel > 0. ? sp.voxel : 0.6;
    const double reach   = out_dir ? D / cos_t + 0.5 : D;
    // The floor runs `over` past the wall near the paint line (bounded by the wall's plane, so it ends cleanly at any
    // voxel), and the blade, a slab on the rest's side of the wall, cuts it back: thick enough to hold that, from `back`
    // outside the skin to the ruling's end inside.
    const double over      = 1.5 * h0;
    const double thick     = over + std::max(0.3, 0.5 * h0);
    const double ruling    = D / cos_t + 0.25 * D + 0.3;
    const double outside   = 0.6;
    const double plain_out = std::max(1.2, 2. * h0);
    const double back      = plain_out + 0.3;
    (void)tan_t;

    // ---- The two skins, and the part for the rulings' clamps.
    indexed_triangle_set S, U;
    S.vertices = U.vertices = region.surface.vertices;
    for (size_t f = 0; f < region.surface.indices.size(); ++f)
        (region.facet_comp[f] == comp ? S : U).indices.push_back(region.surface.indices[f]);
    if (S.indices.empty() || U.indices.empty() || size_t(comp) >= region.loops.size())
        return ps_nearest_cutter(mesh, part, region, comp, sp, nullptr);
    const AABBMesh tree_s(S), tree_u(U), tree_m(mesh);

    // ---- The walls.
    // R7f (the owner's psr7d hand test, 2026-12-05: at the default Depth 2 the Grinch's legs came out a hollow skin open
    // at the waist; psr7c does the same at Depth 2, it was hand tested at 0.2). Which material behind the floor goes
    // with the piece (the cores) is decided behind a second, short barrier: the walls and caps Depth 0.2 builds (its
    // 0.55 mm rulings, and its skin normals over 0.6 mm and 1.5 mm along the line). At Depth 2 the normals gathered
    // over 2 mm turned the waist's rulings so the legs' core ran into the body's past the cap (one core, never taken).
    // Depth still sets the floor and the walls the piece is cut by.
    const bool   use_cores = params.shell_enclose > 0. && params.shell_enclose <= 1.;
    const double core_len  = 0.2 / cos_t + 0.05 + 0.3;
    // R7h: Key depth, the band's depth where the paint goes round the part (capped loops only).
    const double key       = use_cores && sp.key_depth > 0. ? sp.key_depth : 0.;
    const bool   two       = use_cores && (ruling > core_len + 1e-6 || D > 0.6 || key > 0.);
    // Membrane cap (option C, section 15 of the cutter-solid design): the real walls' caps of capped loops.
    const PaintSplitSkinParams::MembraneCap& mcap   = params.membrane;
    const bool                               mem_on = mcap.on && use_cores;
    std::vector<PsWallLoop>         walls, core_walls;
    std::vector<std::vector<Vec3d>> lines;
    for (int pass = 0; pass < (two ? 2 : 1); ++pass) {
    const double       r_n      = pass == 0 ? std::clamp(D, 0.6, 2.) : 0.6;
    const double       ruling_p = pass == 0 ? ruling : std::min(ruling, core_len);
    const PsFacetGrid  grid_s(S, r_n), grid_u(U, r_n);
    for (const PaintSplitLoop& loop : region.loops[size_t(comp)]) {
        std::vector<Vec3d> b = ps_wall_line(loop, 0.2, 0.005);
        const size_t       n = b.size();
        if (n < 4)
            continue;
        std::vector<Vec3d> ns(n), nu(n), side(n);
        for (size_t i = 0; i < n; ++i) {
            Vec3d  an, ga;
            double ar = 0.;
            Vec3d  cs = b[i], cu = b[i];
            ns[i] = nu[i] = Vec3d::Zero();
            for (double r = r_n; r <= 8. * r_n; r *= 2.) {
                grid_s.gather(b[i], r, an, ga, ar);
                if (ar > 0.) {
                    ns[i] = an, cs = ga / ar;
                    break;
                }
            }
            for (double r = r_n; r <= 8. * r_n; r *= 2.) {
                grid_u.gather(b[i], r, an, ga, ar);
                if (ar > 0.) {
                    nu[i] = an, cu = ga / ar;
                    break;
                }
            }
            // Towards the selection along its own skin (the rest's skin may fold back over the line in a crease).
            side[i] = cs - b[i];
            if (side[i].squaredNorm() < 1e-12)
                side[i] = loop.inward;
        }
        // Smoothed along the line (normals over 1.5 mm or Depth, the side over the same).
        const double w = pass == 0 ? std::max(1.5, D) : 1.5;
        for (Vec3d& v : ns)
            if (v.squaredNorm() > 0.)
                v.normalize();
        for (Vec3d& v : nu)
            if (v.squaredNorm() > 0.)
                v.normalize();
        ns   = ps_smooth_along(b, ns, w);
        nu   = ps_smooth_along(b, nu, w);
        side = ps_smooth_along(b, side, w);
        PsWallLoop wl;
        wl.b = b;
        wl.d.resize(n), wl.m.resize(n), wl.m0.resize(n), wl.o.resize(n), wl.mo.resize(n), wl.len.resize(n), wl.thick.resize(n), wl.ext.resize(n);
        wl.back.resize(n), wl.ov.resize(n);
        // The tangent and the square ruling per sample, and which side of t x d0 the rest lies on: one sign for the
        // whole loop (the tangent runs one way round it), so one sample's muddled side vector cannot flip its wall.
        std::vector<Vec3d> tv(n), d0v(n);
        double             orient = 0.;
        for (size_t i = 0; i < n; ++i) {
            // The tangent over half a millimetre each way: the paint line zigzags along mesh edges, and a neighbour
            // pair that doubles back twisted the blade at one sample.
            Vec3d t = Vec3d::Zero();
            {
                size_t jf = (i + 1) % n, jb = (i + n - 1) % n;
                for (size_t k = 1; k < n / 2 && (b[jf] - b[i]).norm() < 0.5; ++k)
                    jf = (i + k + 1) % n;
                for (size_t k = 1; k < n / 2 && (b[jb] - b[i]).norm() < 0.5; ++k)
                    jb = (i + n - k - 1) % n;
                t = b[jf] - b[jb];
                if (t.squaredNorm() < 1e-12)
                    t = b[(i + 1) % n] - b[(i + n - 1) % n];
                t.normalize();
            }
            Vec3d       nS = ns[i].squaredNorm() > 1e-12 ? Vec3d(ns[i].normalized()) : loop.pts.front().normal;
            Vec3d       d0 = -(nS - nS.dot(t) * t);
            if (d0.squaredNorm() < 1e-12)
                d0 = -nS;
            d0.normalize();
            tv[i] = t, d0v[i] = d0;
            orient += t.cross(d0).dot(side[i]);
        }
        const double m0_sign = orient > 0. ? -1. : 1.; // towards the rest
        // R7h: a loop round the part (the same test the caps use, on the square rulings) gets the Key depth band.
        bool key_loop = false, round_loop = false;
        if (pass == 0 && key > 0. && !mem_on) {
            Eigen::Matrix3d A0 = Eigen::Matrix3d::Zero();
            for (size_t i = 0; i < n; ++i)
                A0 += Eigen::Matrix3d::Identity() - d0v[i] * d0v[i].transpose();
            Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> es0(A0);
            round_loop = es0.eigenvalues()(0) >= 0.25 * double(n);
            key_loop   = key > 0. && round_loop;
        }
        // Membrane cap: the walls stay Depth deep and the membrane carries the rest of the band. A loop the membrane
        // cannot cap keeps R7h's cap at Depth (no Key band there).
        if (mem_on)
            key_loop = false;
        wl.key = key_loop;
        wl.len_floor.resize(n);
        // R7h: the band's length per sample, Key depth deep along the square ruling but no more than 40 % of the way
        // across the part along its own ruling (a thin limb: the flat top shrinks towards a point, about R7f's cone).
        // Held to the shortest within 2 mm along the line and smoothed, so the feet do not zigzag where the part's width
        // steps (a zigzag of feet untangled out of the cap left gaps between the cap and the blades' ends).
        std::vector<double> key_len;
        if (key_loop) {
            std::vector<double> raw(n);
            for (size_t i = 0; i < n; ++i) {
                Vec3d m0 = m0_sign * tv[i].cross(d0v[i]);
                if (m0.squaredNorm() < 1e-12)
                    m0 = -side[i];
                m0.normalize();
                Vec3d d = cos_t * d0v[i] + (out_dir ? sin_t : -sin_t) * m0;
                d.normalize();
                double lk = key / cos_t;
                const auto hit = tree_m.query_ray_hit(b[i] + 0.02 * d, d);
                if (hit.is_hit())
                    lk = std::min(lk, 0.4 * (hit.distance() + 0.02));
                raw[i] = lk;
            }
            std::vector<double> sl(n + 1, 0.);
            for (size_t i = 0; i < n; ++i)
                sl[i + 1] = sl[i] + (b[(i + 1) % n] - b[i]).norm();
            const double Ll = sl[n];
            std::vector<Vec3d> held(n, Vec3d::Zero());
            for (size_t i = 0; i < n; ++i) {
                double v = raw[i];
                for (int dir : { -1, 1 })
                    for (size_t k = 1; k < n; ++k) {
                        const size_t j  = dir > 0 ? (i + k) % n : (i + n - k) % n;
                        double       ds = std::abs(sl[j] - sl[i]);
                        ds              = std::min(ds, Ll - ds);
                        if (ds > 2.)
                            break;
                        v = std::min(v, raw[j]);
                    }
                held[i].x() = v;
            }
            held = ps_smooth_along(b, held, 2.);
            key_len.resize(n);
            for (size_t i = 0; i < n; ++i)
                key_len[i] = held[i].x();
        }
        for (size_t i = 0; i < n; ++i) {
            const Vec3d t  = tv[i];
            const Vec3d d0 = d0v[i];
            const Vec3d nS = ns[i].squaredNorm() > 1e-12 ? Vec3d(ns[i].normalized()) : loop.pts.front().normal;
            Vec3d       m0 = m0_sign * t.cross(d0);
            if (m0.squaredNorm() < 1e-12)
                m0 = -side[i];
            m0.normalize();
            // Leaning in: towards the selection (-m0); out: towards the rest.
            Vec3d d = cos_t * d0 + (out_dir ? sin_t : -sin_t) * m0;
            d.normalize();
            Vec3d m = t.cross(d);
            m       = m.squaredNorm() > 1e-12 ? Vec3d(m.normalized()) : m0;
            if (m.dot(m0) < 0.)
                m = -m;
            Vec3d nO = nS + (nu[i].squaredNorm() > 1e-12 ? Vec3d(nu[i].normalized()) : nS);
            nO       = nO.squaredNorm() > 1e-12 ? Vec3d(nO.normalized()) : nS;
            if (nO.dot(d0) > -0.2)
                nO = -d0;
            Vec3d mo = t.cross(nO);
            mo       = mo.squaredNorm() > 1e-12 ? Vec3d(mo.normalized()) : m;
            if (mo.dot(m0) < 0.)
                mo = -mo;
            wl.d[i] = d, wl.m[i] = m, wl.m0[i] = m0, wl.mo[i] = mo;
            wl.d0.push_back(d0);
            // Clamps: the ruling stops just past where it leaves the part (a thin feature), the blade where it would cross
            // to other material or near another stretch of the selection, the outer part before it meets material again.
            double len    = ruling_p;
            double across = -1.;
            {
                const auto hit = tree_m.query_ray_hit(b[i] + 0.02 * d, d);
                if (hit.is_hit())
                    across = hit.distance() + 0.02;
                if (hit.is_hit() && hit.distance() + 0.02 < len)
                    len = hit.distance() + 0.02 + 0.15;
            }
            wl.len_floor[i] = len;
            (void)across;
            if (key_loop)
                len = std::max(len, key_len[i]);
            double th = thick;
            {
                const Vec3d mid = b[i] + 0.5 * len * d;
                const auto  hit = tree_m.query_ray_hit(mid, m);
                if (hit.is_hit() && hit.distance() < th)
                    th = std::max(0.3, hit.distance() + 0.1);
                for (const Vec3d& q : { Vec3d(b[i] + th * m0), Vec3d(b[i] + len * d + th * m) }) {
                    const double dq = std::sqrt(tree_s.squared_distance(q));
                    if (dq < 0.7 * th)
                        th = std::max(0.3, 0.5 * dq);
                }
            }
            double ex = outside;
            {
                const auto hit = tree_m.query_ray_hit(b[i] + 0.01 * nO, nO);
                if (hit.is_hit() && hit.distance() < 2. * ex)
                    ex = std::max(0.05, 0.45 * hit.distance());
            }
            double bk = back;
            {
                const auto hit = tree_m.query_ray_hit(b[i] - 0.01 * d, -d);
                if (hit.is_hit() && hit.distance() < 1.5 * bk)
                    bk = std::max(0.05, 0.6 * hit.distance());
            }
            wl.o[i] = b[i] + ex * nO;
            wl.len[i] = len, wl.thick[i] = th, wl.ext[i] = ex, wl.back[i] = bk;
            wl.ov[i] = std::max(0.1, std::min(over, th - 0.15));
        }
        // The overshoot is held to the thinnest blade within a few mm along the line: the floor near one sample reaches
        // past its neighbours' walls too (a blade thinned at one sample let the floor's overshoot spike through it).
        {
            std::vector<double> sl(n + 1, 0.);
            for (size_t i = 0; i < n; ++i)
                sl[i + 1] = sl[i] + (b[(i + 1) % n] - b[i]).norm();
            const double        Ll = sl[n], win = over + 1.5;
            std::vector<double> ov(n);
            for (size_t i = 0; i < n; ++i) {
                double t = wl.thick[i];
                for (int dir : { -1, 1 })
                    for (size_t k = 1; k < n; ++k) {
                        const size_t j  = dir > 0 ? (i + k) % n : (i + n - k) % n;
                        double       ds = std::abs(sl[j] - sl[i]);
                        ds              = std::min(ds, Ll - ds);
                        if (ds > win)
                            break;
                        t = std::min(t, wl.thick[j]);
                    }
                ov[i] = std::max(0.1, std::min(over, t - 0.15));
            }
            wl.ov = std::move(ov);
        }
        if (pass == 0) {
            lines.push_back(b);
            walls.push_back(std::move(wl));
        } else
            core_walls.push_back(std::move(wl));
    }
    }
    if (canceled())
        return stopped(PaintSplitClaim());
    if (walls.empty())
        return ps_nearest_cutter(mesh, part, region, comp, sp, nullptr);

    // The paint line as a thin ribbon, for the floor's "near the line" test, and each facet's wall.
    indexed_triangle_set ribbon;
    std::vector<Vec3d>   rb_b, rb_d, rb_m, rb_m0;
    std::vector<double>  rb_ov;
    double               len_max = 0.;
    for (size_t k = 0; k < lines.size(); ++k) {
        const std::vector<Vec3d>& b = lines[k];
        for (size_t i = 0; i < b.size(); ++i) {
            rb_b.push_back(b[i]), rb_d.push_back(walls[k].d[i]), rb_m.push_back(walls[k].m[i]), rb_m0.push_back(walls[k].m0[i]);
            rb_ov.push_back(walls[k].ov[i]);
            len_max = std::max(len_max, walls[k].len_floor[i]);
            const Vec3d a = b[i], c = b[(i + 1) % b.size()];
            const Vec3d up = walls[k].d[i] * 1e-3;
            const int   v0 = int(ribbon.vertices.size());
            ribbon.vertices.push_back(a.cast<float>());
            ribbon.vertices.push_back(c.cast<float>());
            ribbon.vertices.push_back((c + up).cast<float>());
            ribbon.indices.emplace_back(v0, v0 + 1, v0 + 2);
        }
    }
    const AABBMesh tree_line(ribbon);

    // ---- The floor.
    PaintSplitSkinParams fp = sp;
    fp.cone_deg              = 180.;
    fp.taper_out             = out_dir;
    // The floor needs no finer voxel at the skin (that was for the walls, which are exact now: at a small Depth the whole
    // floor lies "at the skin" and the refinement made millions of triangles), and a thin one is not smoothed (Taubin would
    // pull it through the skin at a sharp edge).
    fp.skin_refine = 0;
    if (D < 1.)
        fp.skin_pin = std::max(fp.skin_pin, D + 0.1);
    PsShellExtra floor_extra;
    floor_extra.shell       = false;
    floor_extra.plain       = true;
    floor_extra.plain_reach = reach;
    floor_extra.line        = &tree_line;
    floor_extra.line_exempt = len_max + over + h0;
    floor_extra.part_tree   = &tree_m;
    floor_extra.plain_out   = plain_out;
    floor_extra.wall_b      = &rb_b;
    floor_extra.wall_d      = &rb_d;
    floor_extra.wall_m      = &rb_m;
    floor_extra.wall_m0     = &rb_m0;
    floor_extra.wall_ov     = &rb_ov;
    PaintSplitClaim floor = ps_nearest_cutter(mesh, part, region, comp, fp, &floor_extra);
    if (canceled() || floor.stats.canceled)
        return stopped(std::move(floor));
    if (floor.mesh.indices.empty())
        return floor;
    const auto t1 = PsClock::now();

    // ---- The blades (and caps), the cores, the claim.
    PaintSplitClaim out;
    out.stats     = floor.stats;
    size_t n_samples = 0, n_caps = 0;
    std::vector<double> shares;
    size_t              n_filled = 0, n_real = 0, n_fill = 0;
    // Membrane cap spike: per capped real-wall loop, what the membrane did.
    struct MemRec
    {
        size_t             loop{ 0 };
        bool               ok{ false };
        std::string        note;
        std::vector<Vec3d> rim_mid;
        double             wrong{ 0. }, tested{ 0. }, secs{ 0. };
    };
    std::vector<MemRec> mem_recs;
    std::string         mem_rim_log;
    try {
        manifold::ExecutionContext ctx;
        std::vector<manifold::Manifold> blades, caps, core_blades, core_caps;
        auto hull = [](const std::vector<Vec3d>& pts) {
            std::vector<manifold::vec3> v;
            v.reserve(pts.size());
            for (const Vec3d& p : pts)
                v.push_back(ps_mv(p));
            return manifold::Manifold::Hull(v);
        };
        size_t n_core_caps = 0;
        for (int stage = 0; stage < (two ? 2 : 1); ++stage)
        for (const PsWallLoop& wl : stage == 0 ? walls : core_walls) {
            std::vector<manifold::Manifold>& bl = stage == 0 ? blades : core_blades;
            std::vector<manifold::Manifold>& cp = stage == 0 ? caps : core_caps;
            const size_t n = wl.b.size();
            if (stage == 0)
                n_samples += n;
            // A loop round the part: its rulings meet (least squares) well inside it. Badges and bands on one side do
            // not: their rulings are near parallel.
            // (Judged on the square rulings, so the lean cannot decide whether a loop is capped.)
            Eigen::Matrix3d A = Eigen::Matrix3d::Zero(), A0 = Eigen::Matrix3d::Zero();
            Vec3d           rhs = Vec3d::Zero();
            for (size_t i = 0; i < n; ++i) {
                const Eigen::Matrix3d P = Eigen::Matrix3d::Identity() - wl.d[i] * wl.d[i].transpose();
                A += P, rhs += P * wl.b[i];
                A0 += Eigen::Matrix3d::Identity() - wl.d0[i] * wl.d0[i].transpose();
            }
            Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> es(A0);
            const bool capped0 = params.shell_enclose > 0. && params.shell_enclose <= 1. && es.eigenvalues()(0) >= 0.25 * double(n);
            Vec3d      apex   = Vec3d::Zero();
            Vec3d      cap_n = Vec3d::Zero(), cap_c = Vec3d::Zero();
            bool capped = capped0;
            if (capped0) {
                // The apex: over the feet's centre, off their plane only as far as the lean asks (the rulings' own
                // meeting point, least squares, ran far off on a slanted ankle and the cap cut deep into the foot).
                const Vec3d ls = A.ldlt().solve(rhs);
                Vec3d       cen = Vec3d::Zero();
                for (size_t i = 0; i < n; ++i)
                    cen += wl.b[i] + wl.len[i] * wl.d[i];
                cen /= double(n);
                Eigen::Matrix3d cov = Eigen::Matrix3d::Zero();
                double          rmean = 0.;
                for (size_t i = 0; i < n; ++i) {
                    const Vec3d q = wl.b[i] + wl.len[i] * wl.d[i] - cen;
                    cov += q * q.transpose(), rmean += q.norm();
                }
                rmean /= double(n);
                Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> ec(cov);
                const Vec3d  np   = ec.eigenvectors().col(0);
                const double hmax = tan_t * rmean + 0.25;
                // R7h: a Key depth band's top is flat (the frustum's), the apex on the feet's plane.
                const double h    = stage == 0 && wl.key ? 0. : std::isfinite(ls.x()) ? std::clamp((ls - cen).dot(np), -hmax, hmax) : 0.;
                apex              = cen + h * np;
                cap_n = np, cap_c = cen;
            }
            // Membrane cap spike: the real walls' cap of a capped loop, when the membrane can be built.
            manifold::Manifold mem_m;
            bool               mem_ok = false;
            if (stage == 0 && capped && mem_on) {
                Vec3d  msum = Vec3d::Zero();
                double lmax = 0.;
                for (size_t i = 0; i < n; ++i)
                    msum += wl.m[i], lmax = std::max(lmax, wl.len[i]);
                PsMemCap mc = ps_membrane_cap(wl, msum, es.eigenvectors().col(0), tan_t, out_dir ? -1. : 1., key, mcap, tree_m, tree_line, S,
                                              lmax + 0.6);
                if (mc.ok) {
                    mem_m = ColorSplitDetail::to_manifold64(mc.mesh, ctx);
                    if (mem_m.Status() == manifold::Manifold::Error::NoError && !mem_m.IsEmpty())
                        mem_ok = true;
                    else
                        mc.note += "; NOT A SOLID";
                }
                const size_t li = size_t(&wl - walls.data());
                if (!mcap.dump.empty()) {
                    const std::string pre = mcap.dump + "c" + std::to_string(comp) + "_L" + std::to_string(li);
                    std::vector<Vec3d> feet(n);
                    for (size_t i = 0; i < n; ++i)
                        feet[i] = wl.b[i] + wl.len[i] * wl.d[i];
                    ps_dump_line(pre + "_feet.obj", feet);
                    if (!mc.rim.empty())
                        ps_dump_line(pre + "_rim.obj", mc.rim);
                    if (!mc.mesh.indices.empty())
                        ps_dump_obj(pre + "_cap.obj", mc.mesh);
                }
                mem_recs.push_back({ li, mem_ok, std::move(mc.note), std::move(mc.rim_mid), mc.wrong, mc.tested, mc.secs });
            }
            for (size_t i = 0; i < n; ++i) {
                const size_t j   = (i + 1) % n;
                const double past = capped ? (mem_ok ? mcap.past : stage == 0 && wl.key ? 0.6 : 0.3) : 0.;
                const double li  = wl.len[i] + past, lj = wl.len[j] + past;
                const Vec3d  ei  = wl.b[i] + li * wl.d[i], ej = wl.b[j] + lj * wl.d[j];
                // The blade's back: along the skin from the paint line (so it covers what the floor reached under the
                // rest's skin however steep the lean), across the ruling at its foot.
                const Vec3d bi = wl.b[i] + wl.thick[i] * wl.m0[i], bj = wl.b[j] + wl.thick[j] * wl.m0[j];
                // The slab on the rest's side of the wall, from `back` outside the skin (along the wall's plane) to the
                // ruling's end.
                const Vec3d ki = wl.b[i] - wl.back[i] * wl.d[i], kj = wl.b[j] - wl.back[j] * wl.d[j];
                // Each hull spans two segments (three stations), so neighbours overlap by a whole segment: hulls that
                // only shared a station's section left a zero-width crack in their union on a plane through a mesh
                // vertex, and the floor came through it as a flap (the plate at -71.25 degrees); a 0.02 mm overlap was
                // not robust either.
                const size_t g  = (j + 1) % n;
                const double lg = wl.len[g] + past;
                const Vec3d  eg = wl.b[g] + lg * wl.d[g], bg = wl.b[g] + wl.thick[g] * wl.m0[g], kg = wl.b[g] - wl.back[g] * wl.d[g];
                bl.push_back(hull({ wl.b[i], ei, bi, ei + wl.thick[i] * wl.m[i], ki, ki + wl.thick[i] * wl.m[i], wl.b[j], ej, bj,
                                        ej + wl.thick[j] * wl.m[j], kj, kj + wl.thick[j] * wl.m[j], wl.b[g], eg, bg, eg + wl.thick[g] * wl.m[g], kg,
                                        kg + wl.thick[g] * wl.m[g] }));
                bl.push_back(hull({ wl.o[i], wl.b[i], wl.o[i] + wl.thick[i] * wl.mo[i], bi, wl.o[j], wl.b[j], wl.o[j] + wl.thick[j] * wl.mo[j], bj,
                                        wl.o[g], wl.b[g], wl.o[g] + wl.thick[g] * wl.mo[g], bg }));
            }
            if (capped && mem_ok)
                cp.push_back(std::move(mem_m));
            else if (capped) {
                // The cap: one thin solid, the fan from the rulings' feet to the apex and its copy tc behind (towards the
                // rest). One mesh, not a hull per fan triangle: a thousand hulls meeting at the apex overflowed the
                // stack in the union on the owner's figure.
                const double         tc = 0.4;
                indexed_triangle_set cap;
                // Where the feet seen along the feet's plane normal make a simple polygon: that polygon triangulated
                // and lifted back to the feet, a slab tc thick along the normal. A graph over the plane cannot cross
                // itself; the fan from one apex folds over itself wherever the feet are not star-shaped round it (a
                // waist), and the booleans then leaked the leg into the body or not by chance.
                bool projected = false;
                // Seen first along the feet's plane normal, then along the loop's axis (the direction most across its
                // rulings): a waist dipping far out of its plane folds over in the one and not the other.
                const Vec3d cap_axis = es.eigenvectors().col(0);
                for (int pass = 0; pass < 2 && !projected && cap_n.squaredNorm() > 0.5; ++pass) {
                    const Vec3d        cap_dir = pass == 0 ? cap_n : cap_axis;
                    const Vec3d        e1 = cap_dir.unitOrthogonal(), e2 = cap_dir.cross(e1);
                    Polygon            poly;
                    std::vector<Vec3d> feet;
                    for (size_t i = 0; i < n; ++i) {
                        const Vec3d f = wl.b[i] + wl.len[i] * wl.d[i];
                        const Point q(coord_t(scale_((f - cap_c).dot(e1))), coord_t(scale_((f - cap_c).dot(e2))));
                        if (poly.points.empty() || q != poly.points.back())
                            poly.points.push_back(q), feet.push_back(f);
                    }
                    while (poly.points.size() > 1 && poly.points.front() == poly.points.back())
                        poly.points.pop_back(), feet.pop_back();
                    // The feet zigzag a little where the rulings' lengths step (clamped on the far skin): cut out each
                    // small loop the zigzag ties (both crossing edges' inner vertices).
                    auto crosses = [](const Point& a, const Point& b, const Point& c, const Point& d) {
                        auto cr = [](const Point& o, const Point& p, const Point& q) {
                            return double(p.x() - o.x()) * double(q.y() - o.y()) - double(p.y() - o.y()) * double(q.x() - o.x());
                        };
                        // Touching counts (the triangulation wants a strictly simple polygon).
                        const double d1 = cr(a, b, c), d2 = cr(a, b, d), d3 = cr(c, d, a), d4 = cr(c, d, b);
                        if (d1 * d2 > 0. || d3 * d4 > 0.)
                            return false;
                        if (d1 == 0. && d2 == 0.) // collinear: overlapping boxes
                            return std::max(a.x(), b.x()) >= std::min(c.x(), d.x()) && std::max(c.x(), d.x()) >= std::min(a.x(), b.x()) &&
                                   std::max(a.y(), b.y()) >= std::min(c.y(), d.y()) && std::max(c.y(), d.y()) >= std::min(a.y(), b.y());
                        return true;
                    };
                    for (bool again = true; again && poly.points.size() > 12;) {
                        again          = false;
                        const size_t m = poly.points.size();
                        for (size_t i = 0; i < m && !again; ++i)
                            for (size_t k = 2; k <= std::min<size_t>(40, m / 4) && !again; ++k) {
                                const size_t j = (i + k) % m;
                                if (crosses(poly.points[i], poly.points[(i + 1) % m], poly.points[j], poly.points[(j + 1) % m])) {
                                    // Drop i+1 .. j (k vertices), keeping the loop order.
                                    Points             np2;
                                    std::vector<Vec3d> nf2;
                                    for (size_t q = 0; q < m; ++q) {
                                        const size_t off = (q + m - i - 1) % m; // 0 at i+1
                                        if (off < k)
                                            continue;
                                        np2.push_back(poly.points[q]), nf2.push_back(feet[q]);
                                    }
                                    poly.points = std::move(np2), feet = std::move(nf2);
                                    again       = true;
                                }
                            }
                    }
                    // Then the whole loop strictly simple (no two edges but neighbours meeting, no point twice), or the fan.
                    bool simple = poly.points.size() >= 3;
                    {
                        const size_t m = poly.points.size();
                        Points       sorted = poly.points;
                        std::sort(sorted.begin(), sorted.end(), [](const Point& l, const Point& r) { return l.x() < r.x() || (l.x() == r.x() && l.y() < r.y()); });
                        simple = simple && std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end();
                        for (size_t i = 0; i < m && simple; ++i)
                            for (size_t j = i + 2; j < m && simple; ++j)
                                if (!(i == 0 && j + 1 == m) &&
                                    crosses(poly.points[i], poly.points[(i + 1) % m], poly.points[j], poly.points[(j + 1) % m]))
                                    simple = false;
                    }
                    const double a = simple ? poly.area() : 0.;
                    if (a < 0.) {
                        std::reverse(poly.points.begin(), poly.points.end());
                        std::reverse(feet.begin(), feet.end());
                    }
                    // Star-shaped round the apex (seen along the feet's normal): the fan from the apex, a cone for the
                    // taper, is a graph over the plane too.
                    bool star = false;
                    if (pass == 0 && a != 0.) {
                        const Vec2d a2(scale_((apex - cap_c).dot(e1)), scale_((apex - cap_c).dot(e2)));
                        double      turn = 0.;
                        star             = true;
                        const size_t m   = poly.points.size();
                        for (size_t k = 0; k < m && star; ++k) {
                            const Vec2d  p0 = poly.points[k].cast<double>() - a2, p1 = poly.points[(k + 1) % m].cast<double>() - a2;
                            const double dt = std::atan2(cross2(p0, p1), p0.dot(p1));
                            star            = dt > 0.;
                            turn += dt;
                        }
                        star = star && std::abs(turn - 2. * PI) < 1e-6;
                    }
                    const ExPolygons ex = std::abs(a) > 0. && !star ? union_ex(Polygons{ poly }) : ExPolygons();
                    if (star || (ex.size() == 1 && ex.front().holes.empty() &&
                        std::abs(std::abs(ex.front().contour.area()) - std::abs(a)) <= 1e-6 * std::abs(a))) {
                        Triangulation::Indices tri;
                        if (star) {
                            const int m = int(poly.points.size());
                            for (int k = 0; k < m; ++k)
                                tri.emplace_back(k, (k + 1) % m, m);
                        } else
                            tri = Triangulation::triangulate(poly);
                        double ta = 0.;
                        Points tri_pts = poly.points;
                        if (star)
                            tri_pts.emplace_back(coord_t(scale_((apex - cap_c).dot(e1))), coord_t(scale_((apex - cap_c).dot(e2))));
                        for (const Vec3i32& t : tri)
                            ta += 0.5 * double(cross2((tri_pts[t[1]] - tri_pts[t[0]]).cast<double>(), (tri_pts[t[2]] - tri_pts[t[0]]).cast<double>()));
                        if (!tri.empty() && std::abs(std::abs(ta) - std::abs(a)) <= (star ? 1e-3 : 1e-6) * std::abs(a)) {
                            Vec3d up = cap_dir;
                            Vec3d msum = Vec3d::Zero();
                            for (size_t i = 0; i < n; ++i)
                                msum += wl.m[i];
                            if (msum.dot(up) < 0.)
                                up = -up;
                            // R7f: the lean's roof under a projected cap (m, so `up`, points towards the rest: In leans
                            // towards the selection, Out towards the rest), as the fan's apex is pushed for a star.
                            std::vector<Vec3d>     roof;
                            Triangulation::Indices tri_roof;
                            if (!star && tan_t > 0. && !(stage == 0 && wl.key) &&
                                ps_cap_roof(poly, feet, tri, out_dir ? up : Vec3d(-up), tan_t, tree_m, roof, tri_roof))
                                tri = std::move(tri_roof);
                            if (star)
                                feet.push_back(apex);
                            for (const Vec3d& f : feet) {
                                cap.vertices.push_back((f - 0.3 * tc * up).cast<float>());
                                cap.vertices.push_back((f + 0.7 * tc * up).cast<float>());
                            }
                            for (const Vec3d& f : roof) {
                                cap.vertices.push_back((f - 0.3 * tc * up).cast<float>());
                                cap.vertices.push_back((f + 0.7 * tc * up).cast<float>());
                            }
                            if (star)
                                feet.pop_back();
                            for (const Vec3i32& t : tri) {
                                cap.indices.emplace_back(2 * t[0], 2 * t[2], 2 * t[1]);
                                cap.indices.emplace_back(2 * t[0] + 1, 2 * t[1] + 1, 2 * t[2] + 1);
                            }
                            const int nf2 = int(feet.size());
                            for (int k = 0; k < nf2; ++k) {
                                const int f0 = 2 * k, g0 = f0 + 1, f1 = 2 * ((k + 1) % nf2), g1 = f1 + 1;
                                cap.indices.emplace_back(f0, f1, g1);
                                cap.indices.emplace_back(f0, g1, g0);
                            }
                            projected = true;
                        }
                    }
                }
                Vec3d                nsum = Vec3d::Zero();
                std::vector<Vec3d>   nf(n, Vec3d::Zero());
                for (size_t i = 0; i < n && !projected; ++i) {
                    const size_t j  = (i + 1) % n;
                    const Vec3d  fi = wl.b[i] + wl.len[i] * wl.d[i], fj = wl.b[j] + wl.len[j] * wl.d[j];
                    Vec3d        nt = (fj - fi).cross(apex - fi);
                    if (nt.squaredNorm() < 1e-14)
                        continue;
                    nt.normalize();
                    if (nt.dot(wl.m[i]) < 0.)
                        nt = -nt;
                    nf[i] += nt, nf[j] += nt, nsum += nt;
                }
                if (projected || nsum.squaredNorm() > 1e-12) {
                    if (!projected) {
                    nsum.normalize();
                    for (size_t i = 0; i < n; ++i) {
                        const Vec3d fi = wl.b[i] + wl.len[i] * wl.d[i];
                        const Vec3d ni = nf[i].squaredNorm() > 1e-12 ? Vec3d(nf[i].normalized()) : nsum;
                        // Across the fan (mostly behind it), so where the fan leaves the wall at an angle it still overlaps the blade's
                        // end (a cap only touching the blade along the feet's line let the core leak past it).
                        cap.vertices.push_back((fi - 0.3 * tc * ni).cast<float>());
                        cap.vertices.push_back((fi + 0.7 * tc * ni).cast<float>());
                    }
                    const int a0 = int(cap.vertices.size()), a1 = a0 + 1;
                    cap.vertices.push_back((apex - 0.3 * tc * nsum).cast<float>());
                    cap.vertices.push_back((apex + 0.7 * tc * nsum).cast<float>());
                    for (size_t i = 0; i < n; ++i) {
                        const int fi = int(2 * i), gi = fi + 1, fj = int(2 * ((i + 1) % n)), gj = fj + 1;
                        cap.indices.emplace_back(fi, fj, a0);
                        cap.indices.emplace_back(gj, gi, a1);
                        cap.indices.emplace_back(fi, gi, gj);
                        cap.indices.emplace_back(fi, gj, fj);
                    }
                    }
                    // Outward facing: the fan's side faces the selection (against m), the copy the rest.
                    double vol = 0.;
                    for (const Vec3i32& t : cap.indices)
                        vol += cap.vertices[t[0]].cast<double>().dot(cap.vertices[t[1]].cast<double>().cross(cap.vertices[t[2]].cast<double>()));
                    if (vol < 0.)
                        for (Vec3i32& t : cap.indices)
                            std::swap(t[1], t[2]);
                    manifold::Manifold cm = ColorSplitDetail::to_manifold64(cap, ctx);
                    if (cm.Status() == manifold::Manifold::Error::NoError && !cm.IsEmpty())
                        cp.push_back(std::move(cm));
                    else
                        capped = false;
                } else
                    capped = false;
            }
            (stage == 0 ? n_caps : n_core_caps) += capped;
            if (canceled())
                return stopped(std::move(out));
        }
        const manifold::Manifold Bm = manifold::Manifold::BatchBoolean(blades, manifold::OpType::Add).AsOriginal();
        const manifold::Manifold Cm = caps.empty() ? manifold::Manifold() : manifold::Manifold::BatchBoolean(caps, manifold::OpType::Add).AsOriginal();
        const manifold::Manifold Fm = ColorSplitDetail::to_manifold64(floor.mesh, ctx);
        if (Bm.Status() != manifold::Manifold::Error::NoError || Fm.Status() != manifold::Manifold::Error::NoError)
            throw std::runtime_error("the walls or the floor are not a solid");
        const uint32_t id_b = uint32_t(Bm.OriginalID()), id_c = Cm.IsEmpty() ? 0xFFFFFFFFu : uint32_t(Cm.OriginalID()),
                       id_f = uint32_t(Fm.OriginalID());
        manifold::Manifold K = Fm - Bm;
        // Membrane cap spike: the caps' rims (their prisms' outer contour at mid-thickness) in material and not inside a
        // wall's blade, where the cut could leak round the cap; P0's "rim in material".
        if (!mem_recs.empty() && !mcap.dump.empty()) {
            const indexed_triangle_set bits = ColorSplitDetail::from_meshgl64(Bm.GetMeshGL64());
            const AABBMesh             tree_b(bits);
            auto inside = [](const AABBMesh& t, const Vec3d& p) {
                int votes = 0;
                for (const Vec3d& dir : { Vec3d(0.5773, 0.5774, 0.5774), Vec3d(-0.3127, 0.8011, -0.5103), Vec3d(0.7071, -0.1234, -0.6963) }) {
                    size_t k = 0;
                    for (const AABBMesh::hit_result& hr : t.query_ray_hits(p, dir.normalized()))
                        k += hr.distance() > 0.;
                    votes += int(k % 2);
                }
                return votes >= 2;
            };
            std::ostringstream os;
            os.setf(std::ios::fixed);
            os.precision(1);
            for (const MemRec& r : mem_recs) {
                if (r.rim_mid.empty())
                    continue;
                size_t in_part = 0, uncovered = 0;
                for (const Vec3d& p : r.rim_mid)
                    if (inside(tree_m, p)) {
                        ++in_part;
                        uncovered += !inside(tree_b, p);
                    }
                os << " L" << r.loop << " rim in material " << 100. * double(in_part) / double(r.rim_mid.size()) << " %, uncovered by the walls "
                   << 100. * double(uncovered) / double(r.rim_mid.size()) << " %;";
            }
            mem_rim_log = os.str();
            ps_dump_obj(mcap.dump + "c" + std::to_string(comp) + "_blades.obj", bits);
            if (!Cm.IsEmpty())
                ps_dump_obj(mcap.dump + "c" + std::to_string(comp) + "_caps.obj", ColorSplitDetail::from_meshgl64(Cm.GetMeshGL64()));
        }
        // The short barrier for the cores (R7f), or the walls themselves at Depth 0.2 and under.
        manifold::Manifold Bc = Bm, Cc = Cm;
        if (two) {
            Bc = manifold::Manifold::BatchBoolean(core_blades, manifold::OpType::Add).AsOriginal();
            Cc = core_caps.empty() ? manifold::Manifold() : manifold::Manifold::BatchBoolean(core_caps, manifold::OpType::Add).AsOriginal();
            if (Bc.Status() != manifold::Manifold::Error::NoError)
                throw std::runtime_error("the short walls are not a solid");
        }
        const uint32_t id_bc = uint32_t(Bc.OriginalID()), id_cc = Cc.IsEmpty() ? 0xFFFFFFFFu : uint32_t(Cc.OriginalID());
        // The cores: the part behind the floor, closed by the walls and the caps.
        if (use_cores) {
            const manifold::Manifold Pm = ColorSplitDetail::to_manifold64(mesh, ctx);
            if (Pm.Status() != manifold::Manifold::Error::NoError)
                throw std::runtime_error("the part is not a solid");
            // The parts the walls and caps cut off the part, decided on the part's own skin (not the floor, which a
            // coarse voxel under a small Depth leaves ragged): one whose skin is the selection's, enclosed mostly by
            // that skin rather than by the walls and caps (a leg, not a thick limb under a narrow band), goes whole
            // to the piece.
            manifold::Manifold inner = Pm - Bc;
            if (!Cc.IsEmpty())
                inner = inner - Cc;
            std::vector<manifold::Manifold> joined;
            // R7h: the part cut by the real walls and caps, in pieces (once, when a core behind the short barrier joins).
            std::vector<manifold::Manifold> real_parts;
            bool                            real_done = false;
            for (manifold::Manifold& c : inner.Decompose()) {
                if (canceled())
                    return stopped(std::move(out));
                if (c.Volume() < 1.)
                    continue;
                const manifold::MeshGL64 gl = c.GetMeshGL64();
                const size_t             np = size_t(gl.numProp);
                auto vtx = [&](size_t f, size_t k) {
                    const size_t v = size_t(gl.triVerts[3 * f + k]);
                    return Vec3d(gl.vertProperties[np * v], gl.vertProperties[np * v + 1], gl.vertProperties[np * v + 2]);
                };
                double a_all = 0., a_wall = 0.;
                std::vector<std::pair<size_t, double>> skin_faces;
                for (size_t run = 0; run + 1 < gl.runIndex.size() && run < gl.runOriginalID.size(); ++run)
                    for (size_t f = size_t(gl.runIndex[run]) / 3; f < size_t(gl.runIndex[run + 1]) / 3; ++f) {
                        const double a = 0.5 * (vtx(f, 1) - vtx(f, 0)).cross(vtx(f, 2) - vtx(f, 0)).norm();
                        a_all += a;
                        if (gl.runOriginalID[run] == id_bc || gl.runOriginalID[run] == id_cc)
                            a_wall += a;
                        else
                            skin_faces.emplace_back(f, a);
                    }
                if (a_wall <= 0.)
                    continue; // no wall round it: the whole part
                double a_s = 0., a_u = 0.;
                for (const auto& [f, a] : skin_faces) {
                    const Vec3d g = (vtx(f, 0) + vtx(f, 1) + vtx(f, 2)) / 3.;
                    (tree_u.squared_distance(g) < tree_s.squared_distance(g) ? a_u : a_s) += a;
                    if (a_u > 0.02 * a_all)
                        break;
                }
                const double share = a_s + a_wall > 0. ? a_s / (a_s + a_wall) : 0.;
                shares.push_back(a_u > 0.02 * a_all ? 0. : share);
                if (a_u <= 0.02 * a_all && share >= params.shell_enclose) {
                    ++n_filled;
                    if (!two) {
                        joined.push_back(c);
                        continue;
                    }
                    // R7h: where the real walls and cap close on their own, the piece's side of them is what joins: the
                    // pieces of the part they cut off that lie mostly inside this core. Leaning in, that leaves out the
                    // wedge between the short barrier and the real cap (inside the core, on the rest's side of the real
                    // walls: R7g gave it to the piece, the likely reason In stopped near 26 degrees on the legs); leaning
                    // out it takes the band beyond the short barrier. Where the real walls leak (R7g's Depth 2 waist: one
                    // piece, the legs and the body), nothing qualifies and the short barrier's fill below decides.
                    if (!real_done) {
                        manifold::Manifold x = Pm - Bm;
                        if (!Cm.IsEmpty())
                            x = x - Cm;
                        real_parts = x.Decompose();
                        real_done  = true;
                    }
                    {
                        const double                    vc = c.Volume();
                        double                          in_c = 0.;
                        std::vector<manifold::Manifold> got;
                        for (const manifold::Manifold& x : real_parts) {
                            const double vx = x.Volume();
                            if (vx < 1.)
                                continue;
                            const double ov = (x ^ c).Volume();
                            if (ov >= 0.5 * vx) {
                                got.push_back(x);
                                in_c += ov;
                            }
                        }
                        if (in_c >= 0.5 * vc) {
                            for (manifold::Manifold& x : got)
                                joined.push_back(std::move(x));
                            ++n_real;
                            continue;
                        }
                    }
                    ++n_fill;
                    // Decided behind the short barrier, cut by the real one: the piece keeps the Depth walls and
                    // caps (and their In/Out lean) as its faces, not the short barrier's. The short barrier goes back
                    // in first, so where its cap strays outside the real walls and cap it leaves no notch; what that
                    // brings in across the real cap (on the rest's side) comes off as its own crumbs and stays out.
                    std::vector<manifold::Manifold> fill{ c, Bc };
                    if (!Cc.IsEmpty())
                        fill.push_back(Cc);
                    manifold::Manifold d = manifold::Manifold::BatchBoolean(fill, manifold::OpType::Add) - Bm;
                    if (!Cm.IsEmpty())
                        d = d - Cm;
                    d = d ^ Pm;
                    for (manifold::Manifold& e : d.Decompose()) {
                        const double ve = e.Volume();
                        if (ve >= 1. && (e ^ c).Volume() >= 0.5 * ve)
                            joined.push_back(std::move(e));
                    }
                }
            }
            if (!joined.empty()) {
                joined.push_back(K);
                K = manifold::Manifold::BatchBoolean(joined, manifold::OpType::Add);
            }
        }
        if (canceled())
            return stopped(std::move(out));
        manifold::MeshGL64         gl  = K.GetMeshGL64();
        const indexed_triangle_set its = ColorSplitDetail::from_meshgl64(gl);
        out.wall.assign(its.indices.size(), 0);
        if (gl.runIndex.size() == gl.runOriginalID.size() + 1)
            for (size_t run = 0; run < gl.runOriginalID.size(); ++run)
                if (gl.runOriginalID[run] == id_b || gl.runOriginalID[run] == id_c || gl.runOriginalID[run] == id_bc || gl.runOriginalID[run] == id_cc)
                    for (size_t f = size_t(gl.runIndex[run]) / 3; f < size_t(gl.runIndex[run + 1]) / 3 && f < out.wall.size(); ++f)
                        out.wall[f] = 1;
        out.mesh = its;
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << "Paint split Shell: region " << comp + 1 << ": the walls could not be cut (" << e.what() << ")";
        out.mesh.clear();
        out.wall.clear();
        out.error = PaintSplitError::VoxelFailed;
        return out;
    }
    out.stats.triangles          = out.mesh.indices.size();
    out.stats.shell_cores        = shares.size();
    out.stats.shell_cores_filled = n_filled;
    out.stats.shell_core_floor   = shares;
    out.stats.shell_wall_samples = n_samples;
    out.stats.shell_caps         = n_caps;
    out.stats.shell_wall_s       = ps_secs_since(t1);
    size_t n_key = 0;
    for (const PsWallLoop& wl : walls)
        n_key += wl.key;
    out.stats.shell_key_loops  = n_key;
    out.stats.shell_real_joins = n_real;
    out.stats.shell_fill_joins = n_fill;
    if (mem_on) {
        std::ostringstream os;
        os.setf(std::ios::fixed);
        os.precision(3);
        for (const MemRec& r : mem_recs) {
            out.stats.membrane_caps += r.ok;
            out.stats.membrane_refused += !r.ok;
            out.stats.membrane_s += r.secs;
            os << "\n      membrane L" << r.loop << ": " << (r.ok ? "CAP" : "R7h cap kept") << " (" << r.note << "), " << r.secs << " s";
        }
        if (!mem_rim_log.empty())
            os << "\n      membrane rims:" << mem_rim_log;
        out.stats.membrane_log = os.str();
        BOOST_LOG_TRIVIAL(info) << "Paint split Shell: region " << comp + 1 << ", membrane caps " << out.stats.membrane_caps << ", kept R7h's "
                                << out.stats.membrane_refused << ";" << out.stats.membrane_log;
    }
    if (n_key > 0 && n_fill > 0) {
        // R7h: the real walls did not close round a core that joins: the short barrier's fill would mix the band with the
        // short barrier's cone (a doubled wall at the seam). Redone without the band: R7f's cone at this Taper.
        BOOST_LOG_TRIVIAL(info) << "Paint split Shell: region " << comp + 1 << ": the Key depth band did not close round a core; cut without it";
        PaintSplitSkinParams q = params;
        q.key_depth            = 0.;
        PaintSplitClaim r      = ps_shell_cutter(mesh, part, region, comp, q);
        r.stats.shell_key_loops    = n_key;
        r.stats.shell_key_fallback = true;
        return r;
    }
    BOOST_LOG_TRIVIAL(info) << "Paint split Shell: region " << comp + 1 << ", depth " << D << " mm, taper " << sp.taper_pct << " % "
                            << (out_dir ? "out" : "in") << ", key depth " << key << " mm, " << walls.size() << " wall loop(s) of " << n_samples << " samples, "
                            << n_caps << " capped, " << shares.size() << " core(s), " << n_filled << " joined; floor "
                            << ps_secs_since(t0) - out.stats.shell_wall_s << " s, walls " << out.stats.shell_wall_s << " s";
    return out;
}

} // namespace

std::vector<size_t> paint_split_untangle_loop(const std::vector<Vec3d>& loop, const Vec3d& normal, double* dev)
{
    if (dev != nullptr)
        *dev = 0.;
    if (loop.size() < 4 || normal.squaredNorm() < 1e-12) {
        std::vector<size_t> all(loop.size());
        for (size_t i = 0; i < all.size(); ++i)
            all[i] = i;
        return all;
    }
    const Vec3d        nk = normal.normalized();
    const Vec3d        uk = (std::abs(nk.x()) < 0.9 ? Vec3d::UnitX() : Vec3d::UnitY()).cross(nk).normalized();
    const Vec3d        wk = nk.cross(uk);
    std::vector<Vec2d> g;
    g.reserve(loop.size());
    for (const Vec3d& p : loop)
        g.emplace_back(p.dot(uk), p.dot(wk));
    std::vector<size_t> keep = ps_mem_untangle(g);
    if (dev != nullptr)
        *dev = ps_mem_untangle_dev(loop, keep);
    return keep;
}

PaintSplitPart paint_split_prepare_part(const indexed_triangle_set& mesh)
{
    PaintSplitPart out;
    indexed_triangle_set fixed;
    out.ok   = paint_split_repair(mesh, fixed, nullptr, out.repair);
    out.mesh = out.repair.needed ? std::move(fixed) : mesh;
    uint64_t h = 1469598103934665603ull;
    h          = ps_hash_vec(h, out.mesh.vertices);
    h          = ps_hash_vec(h, out.mesh.indices);
    out.hash   = h;
    out.cache  = std::make_shared<PaintSplitPart::Cache>();
    return out;
}

uint64_t paint_split_claim_key(const PaintSplitPart& part, const PaintSplitRegion& region, int comp, const PaintSplitSkinParams& p)
{
    uint64_t h = 1469598103934665603ull;
    h          = ps_hash_val(h, uint32_t(4)); // the engine version (R3: the cone gate; 4: its tie rule over every U facet at a
                                                  // vertex or edge)
    h          = ps_hash_val(h, part.hash);
    h          = ps_hash_vec(h, region.surface.vertices);
    h          = ps_hash_vec(h, region.surface.indices);
    h          = ps_hash_vec(h, region.facet_comp);
    h          = ps_hash_val(h, comp);
    for (double v : { p.depth, p.voxel, p.smoothing, p.simplify, p.skin_smoothing })
        h = ps_hash_val(h, v);
    h = ps_hash_val(h, uint64_t(p.max_samples));
    h = ps_hash_val(h, uint64_t(p.max_cells));
    for (int v : { int(p.dense), p.skin_refine, p.root_iterations, int(p.allow_complement), p.skin_extra_passes })
        h = ps_hash_val(h, v);
    h = ps_hash_val(h, p.skin_pin);
    h = ps_hash_val(h, p.skin_ramp);
    h = ps_hash_vec(h, p.exclude_components);
    // R3: the gate (off hashes the same whatever its other settings).
    const bool cone = paint_split_cone_on(p);
    h               = ps_hash_val(h, int(cone));
    if (cone)
        for (double v : { p.cone_deg, p.cone_normal_mm, p.cone_ramp })
            h = ps_hash_val(h, v);
    // R7: the style, hashed only when it is not the nearest skin, so a nearest-skin claim keeps its key.
    if (p.style != PaintSplitStyle::NearestSkin) {
        h = ps_hash_val(h, int(p.style));
        if (p.style == PaintSplitStyle::Shell) {
            h = ps_hash_val(h, uint32_t(0x5237Eu)); // R7e Shell (walls swept from the paint line, cut with booleans)
            h = ps_hash_val(h, p.shell_enclose);
            // R7h: the steeper taper mapping, the real walls' own cores, and Key depth (hashed only when on).
            h = ps_hash_val(h, uint32_t(0x52370u));
            if (p.key_depth > 0.)
                h = ps_hash_val(h, p.key_depth);
            // Membrane cap spike: hashed only when on.
            if (p.membrane.on) {
                const PaintSplitSkinParams::MembraneCap& mc = p.membrane;
                h = ps_hash_val(h, uint32_t(0x4D454Du));
                for (double v : { mc.skirt, mc.thick, mc.grid, mc.grid_fine, mc.fine_band, mc.smin, mc.eps, mc.past, mc.one_side_max,
                                  mc.untangle_max })
                    h = ps_hash_val(h, v);
                for (int v : { mc.taubin, int(mc.untangle) })
                    h = ps_hash_val(h, v);
            }
        }
    }
    // R7c: the taper, hashed only when on, so a straight claim keeps its key; R7d: its direction only when out.
    if (p.taper_pct > 0.) {
        h = ps_hash_val(h, p.taper_pct);
        if (p.taper_out)
            h = ps_hash_val(h, uint32_t(0x4F55u));
    }
    return h == 0 ? 1 : h;
}

PaintSplitClaim paint_split_nearest_cutter(const indexed_triangle_set& mesh, const PaintSplitRegion& region, int comp,
                                           const PaintSplitSkinParams& params)
{
    return ps_nearest_cutter(mesh, nullptr, region, comp, params);
}

PaintSplitClaim paint_split_nearest_cutter(const PaintSplitPart& part, const PaintSplitRegion& region, int comp,
                                           const PaintSplitSkinParams& params)
{
    PaintSplitClaim c = ps_nearest_cutter(part.mesh, &part, region, comp, params);
    if (!c.mesh.indices.empty())
        c.key = paint_split_claim_key(part, region, comp, params);
    return c;
}

indexed_triangle_set paint_split_nearest_claim(const indexed_triangle_set& mesh, const PaintSplitRegion& region, int comp,
                                               const PaintSplitSkinParams& params, double* voxel_used)
{
    PaintSplitSkinParams p = params;
    p.allow_complement     = false;
    PaintSplitClaim c      = paint_split_nearest_cutter(mesh, region, comp, p);
    if (voxel_used != nullptr)
        *voxel_used = c.stats.voxel;
    return std::move(c.mesh);
}

} // namespace Slic3r
