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

#include <manifold/manifold.h>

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
#include <limits>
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
    bool             complement{ false };
    BoundingBoxf3    box;
    std::atomic<size_t>* queries{ nullptr };
    const PsCone*    cone{ nullptr }; // R3: on, or null / off for R2's field
    const PsTieNormals* tie{ nullptr }; // R3's tie rule over every U facet at a vertex or edge; null: the facet returned

    // The claim's own term f (< 0 = claimed) without the clip and the box, with R3's tie rule and gate: p's nearest
    // selected point cs on S facet fs, ds and du its distances to S and U; `nq` counts the extra queries.
    double claim_f(const Vec3d& p, double ds, int fs, const Vec3d& cs, double du, int fu, const Vec3d& cu, size_t& nq) const
    {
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
    const double taper_c = params.taper_pct > 0. ? std::cos(std::atan(std::min(params.taper_pct, 100.) / 100.)) : 1.;
    const bool   taper_out = params.taper_out && taper_c < 1.;
    // R7d: leaning out, the wall's foot lies Depth under the rest's skin, Depth / taper_c from the selection.
    const double reach = depth > 0. && !filled ? (taper_out ? depth / taper_c : depth) :
                                                 std::min(0.5 * sb.size().norm() + 5., 0.5 * mb.size().norm());
    BoundingBoxf3 box(sb.min - Vec3d::Constant(reach + 1.), sb.max + Vec3d::Constant(reach + 1.));
    box.min = box.min.cwiseMax(mb.min - Vec3d::Constant(1.));
    box.max = box.max.cwiseMin(mb.max + Vec3d::Constant(1.));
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


// R7c Shell (the owner's R7b hand test, 2026-12-03: Projected "cut straight down and too deep, and stripped the skin off the
// legs"). The claim is the nearest skin's no deeper than Depth, its walls tapered: a skin of constant depth that follows the
// surface. The material deeper than Depth that the unlimited claim would also take (the core) is a claim of its own (the
// field with only what lies deeper than Depth), cut into its connected components inside the part; a component whose surface
// lies mostly on the floor (the floor wraps it: a leg painted all round) joins the piece whole, so a thin feature comes off
// solid. One that the rest of the part bounds (under a band, behind a badge) stays with the rest. With cores joined the claim
// is evaluated once more with Depth lifted inside them, so it stays one field (no booleans between near-coincident walls).
PaintSplitClaim ps_shell_cutter(const indexed_triangle_set& mesh, const PaintSplitPart* part, const PaintSplitRegion& region, int comp,
                                const PaintSplitSkinParams& params)
{
    PaintSplitSkinParams sp = params;
    sp.style                = PaintSplitStyle::NearestSkin;
    sp.dense                = false;
    sp.allow_complement     = false;
    // R7d: never quite straight. At 0 % the wall is the two skins' bisector, which in a crease (a leg fused into a sack)
    // runs along near-ties that rounding splits into frills and flaps (the owner's 0 % hand test; on his legs 0 % left
    // 212 mm2 of crumbs on the cut, 6 % 15 mm2, 15 % 21 mm2). A 6 % lean (3.4 degrees, 0.18 mm at 3 mm deep) moves the
    // wall off them and still looks straight.
    if (sp.taper_pct < PaintSplitShellMinTaper) {
        sp.taper_pct = PaintSplitShellMinTaper;
        sp.taper_out = false;
    }
    auto canceled = [&params]() { return params.cancel != nullptr && params.cancel->load(std::memory_order_relaxed); };
    const PsShellExtra plain; // the Shell's tie rule, no floors
    if (sp.depth <= 0. || !(params.shell_enclose > 0. && params.shell_enclose <= 1.))
        return ps_nearest_cutter(mesh, part, region, comp, sp, &plain);
    const auto t0 = PsClock::now();
    // The cores: the unlimited claim deeper than Depth.
    PaintSplitSkinParams cp = sp;
    cp.depth                = 0.;
    PsShellExtra core_extra;
    core_extra.floor_min = sp.depth;
    PaintSplitClaim core = ps_nearest_cutter(mesh, part, region, comp, cp, &core_extra);
    if (canceled()) {
        core.mesh.clear();
        core.stats.canceled = true;
        return core;
    }
    std::vector<double>  shares;
    indexed_triangle_set filled;
    if (!core.mesh.indices.empty()) {
        try {
            manifold::ExecutionContext ctx;
            const manifold::Manifold   Cm = ColorSplitDetail::to_manifold64(core.mesh, ctx);
            const manifold::Manifold   Pm = ColorSplitDetail::to_manifold64(mesh, ctx);
            if (Cm.Status() != manifold::Manifold::Error::NoError || Pm.Status() != manifold::Manifold::Error::NoError)
                throw std::runtime_error("the core or the part is not a solid");
            // The selected skin, for the floor test: a core facet is on the floor when its centroid lies Depth (to about a
            // voxel) under the selection.
            // R7d: leaning out, the floor also runs under the rest's skin next to the paint line, Depth under it.
            indexed_triangle_set S, U;
            S.vertices = region.surface.vertices;
            U.vertices = region.surface.vertices;
            for (size_t f = 0; f < region.surface.indices.size(); ++f) {
                const int c = region.facet_comp[f];
                if (c == comp)
                    S.indices.push_back(region.surface.indices[f]);
                else if (c < 0 || std::find(sp.exclude_components.begin(), sp.exclude_components.end(), c) == sp.exclude_components.end())
                    U.indices.push_back(region.surface.indices[f]);
            }
            const bool     out_floor = sp.taper_out && sp.taper_pct > 0. && !U.indices.empty();
            const AABBMesh tree_s(S);
            std::unique_ptr<AABBMesh> tree_u;
            if (out_floor)
                tree_u = std::make_unique<AABBMesh>(U);
            const double   tol = std::max(0.3, 0.75 * core.stats.voxel);
            for (manifold::Manifold& c : (Cm ^ Pm).Decompose()) {
                if (c.Volume() < 1.)
                    continue; // specks along the part's skin
                const indexed_triangle_set its = ColorSplitDetail::from_manifold(c);
                double                     a_all = 0., a_floor = 0.;
                for (const Vec3i32& t : its.indices) {
                    const Vec3d  v0 = its.vertices[t[0]].cast<double>(), v1 = its.vertices[t[1]].cast<double>(),
                                 v2 = its.vertices[t[2]].cast<double>();
                    const double a  = 0.5 * (v1 - v0).cross(v2 - v0).norm();
                    a_all += a;
                    const Vec3d  g  = (v0 + v1 + v2) / 3.;
                    double       dd = std::sqrt(tree_s.squared_distance(g));
                    if (out_floor)
                        dd = std::min(dd, std::sqrt(tree_u->squared_distance(g)));
                    if (std::abs(dd - sp.depth) <= tol)
                        a_floor += a;
                }
                const double share = a_all > 0. ? a_floor / a_all : 0.;
                shares.push_back(share);
                if (share >= params.shell_enclose)
                    its_merge(filled, its);
            }
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(error) << "Paint split Shell: region " << comp + 1 << ": the cores were not tested (" << e.what() << ")";
            filled.clear();
        }
    }
    if (canceled()) {
        core.mesh.clear();
        core.stats.canceled = true;
        return core;
    }
    const double    core_s = ps_secs_since(t0);
    PaintSplitClaim out;
    size_t          n_filled = 0;
    if (filled.indices.empty())
        out = ps_nearest_cutter(mesh, part, region, comp, sp, &plain);
    else {
        const AABBMesh tree_f(filled);
        PsShellExtra   fill_extra;
        fill_extra.fill = &tree_f;
        out             = ps_nearest_cutter(mesh, part, region, comp, sp, &fill_extra);
        for (double v : shares)
            n_filled += v >= params.shell_enclose;
    }
    out.stats.shell_cores        = shares.size();
    out.stats.shell_cores_filled = n_filled;
    out.stats.shell_core_floor   = shares;
    out.stats.field_s += core.stats.field_s;
    out.stats.mesh_s += core_s - core.stats.field_s;
    BOOST_LOG_TRIVIAL(info) << "Paint split Shell: region " << comp + 1 << ", depth " << sp.depth << " mm, taper " << sp.taper_pct << " %, "
                            << shares.size() << " core(s), " << n_filled << " joined the piece (" << core_s << " s for the cores)";
    return out;
}

} // namespace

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
            h = ps_hash_val(h, uint32_t(0x5245u)); // R7d Shell (the cores as their own field; taper to 100 %, in or out)
            h = ps_hash_val(h, p.shell_enclose);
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
