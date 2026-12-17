// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright the EdgeSlicer contributors.
//
// The import EdgeSlicer does (ColorSplitPartition.cpp to_manifold64): MeshGL64 with tolerance 1e-5, Merge(), then
// AsOriginal(). Manifold 3.5.2's C API has no setter for MeshGL64::tolerance, so this one call is C++. The result is
// a ManifoldManifold* that the C API owns (manifold_delete_manifold frees it).
#include <manifold/manifold.h>
#include <manifold/manifoldc.h>

#include <new>

//
// With `face_id` the input triangle index is passed as MeshGL64::faceID and the run gets a reserved original ID
// instead of AsOriginal() (which resets faceID): the export's faceID is then the source facet index. That also stops
// Manifold collapsing edges between coplanar input triangles unless they are colinear (edge_op.cpp), so it is an
// option, not the default. `out_id` receives the original ID either way.
extern "C" ManifoldManifold* psw_import_meshgl64(const double* verts, size_t nv, const uint64_t* tris, size_t nt, double tolerance,
                                                 int merge, int face_id, uint32_t* out_id)
{
    try {
        manifold::MeshGL64 m;
        m.numProp = 3;
        m.vertProperties.assign(verts, verts + nv * 3);
        m.triVerts.assign(tris, tris + nt * 3);
        m.tolerance = tolerance;
        if (merge)
            m.Merge();
        manifold::Manifold r;
        if (face_id) {
            m.faceID.resize(m.NumTri());
            for (size_t i = 0; i < m.faceID.size(); ++i)
                m.faceID[i] = i;
            const uint32_t id = manifold::Manifold::ReserveIDs(1);
            m.runIndex      = { 0, uint64_t(m.triVerts.size()) };
            m.runOriginalID = { id };
            r               = manifold::Manifold(m);
            *out_id         = id;
        } else {
            r       = manifold::Manifold(m).AsOriginal();
            *out_id = uint32_t(r.OriginalID());
        }
        void* mem = manifold_alloc_manifold();
        return reinterpret_cast<ManifoldManifold*>(new (mem) manifold::Manifold(std::move(r)));
    } catch (...) {
        return nullptr;
    }
}
