#ifndef slic3r_SurfaceCollision_hpp_
#define slic3r_SurfaceCollision_hpp_

// Surface Collision (EdgeSlicer, 2026-12-11): where the surfaces of two parts touch or cross.
//
// Pure geometry for the "Surface Collision" view option. Each body is a mesh with its world
// transform. For every pair of bodies whose (tolerance inflated) world boxes overlap, the
// triangles near the other body are tested in world coordinates:
//  - two faces lying on one another (parallel, facing each other, within the tolerance) give a
//    contact PATCH: the part of one triangle that lies over the other;
//  - any other two triangles that meet give a SEGMENT where they meet. A segment is CROSSING when
//    the parts really interpenetrate there (each triangle reaches more than the tolerance behind
//    the other's face), otherwise TOUCH (a footprint edge, an edge resting on a face).
// See tests/design_surface_collision.md in the main checkout for the reasoning.

#include "AABBTreeIndirect.hpp"
#include "BoundingBox.hpp"
#include "Point.hpp"
#include "TriangleMesh.hpp"

#include <functional>
#include <memory>
#include <vector>

namespace Slic3r {
namespace SurfaceCollision {

// 0.02 mm: below the slicer's XY resolution (0.0125 mm default) plus float noise of stored
// coordinates, so faces placed on each other count while a 0.1 mm clearance never does.
constexpr double DefaultTolerance = 0.02;

// A mesh with an AABB tree in its own (local) coordinates. Built once per mesh and shared by every
// body (instance, transform) that uses it, so moving a part never rebuilds a tree.
class MeshIndex
{
public:
    explicit MeshIndex(std::shared_ptr<const TriangleMesh> mesh);

    const indexed_triangle_set     &its() const { return m_mesh->its; }
    const AABBTreeIndirect::Tree3f &tree() const { return m_tree; }
    const BoundingBoxf3            &bbox() const { return m_bbox; }
    const TriangleMesh             *mesh() const { return m_mesh.get(); }

private:
    std::shared_ptr<const TriangleMesh> m_mesh;
    AABBTreeIndirect::Tree3f            m_tree;
    BoundingBoxf3                       m_bbox;
};

struct Body
{
    std::shared_ptr<const MeshIndex> index;
    Transform3d                      trafo{ Transform3d::Identity() };
};

struct Segment
{
    Vec3d  a, b;
    // Outward world normals of the two triangles that meet here (body_a's, then body_b's).
    Vec3d  normal_a, normal_b;
    size_t body_a = 0, body_b = 0;
    bool   crossing = false;
    double length() const { return (b - a).norm(); }
};

struct Patch
{
    // Convex polygon in world coordinates, on body_b's face.
    std::vector<Vec3d> polygon;
    // Outward normal of body_b's face (body_a's face looks the other way).
    Vec3d              normal;
    size_t             body_a = 0, body_b = 0;
    double             area = 0.;
};

struct Params
{
    double tolerance = DefaultTolerance;
    // Faces count as parallel within this angle.
    double parallel_angle_deg = 1.;
};

struct Result
{
    std::vector<Segment> segments;
    std::vector<Patch>   patches;
    size_t               pairs_tested   = 0;
    size_t               triangle_tests = 0;
    bool                 cancelled      = false;

    double contact_area() const;
    double segment_length(bool crossing) const;
    bool   empty() const { return segments.empty() && patches.empty(); }
};

// cancel() is polled now and then; when it returns true the result is partial and marked cancelled.
Result detect(const std::vector<Body> &bodies, const Params &params = Params(), const std::function<bool()> &cancel = {});

// One pair of world triangles (exposed for the tests). Appends at most one segment or one patch.
// Returns true when they touch or cross.
bool test_triangles(const Vec3d a[3], const Vec3d b[3], const Params &params, std::vector<Segment> &segments, std::vector<Patch> &patches);

} // namespace SurfaceCollision
} // namespace Slic3r

#endif // slic3r_SurfaceCollision_hpp_
