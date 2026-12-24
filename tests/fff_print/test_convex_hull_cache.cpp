#include <catch2/catch.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

using namespace Slic3r;

namespace {

// ModelVolume keeps the transformation its cached 2D convex hull was made with to itself. An explicit instantiation may
// name a private member, so the tests can look at it without a change to the class.
Transform3d ModelVolume::*cached_hull_matrix();
template<Transform3d ModelVolume::*Member> struct CachedHullMatrix
{
    friend Transform3d ModelVolume::*cached_hull_matrix() { return Member; }
};
template struct CachedHullMatrix<&ModelVolume::m_cached_trans_matrix>;

// Leaves junk in freed heap blocks of the size of a ModelVolume, as a long session or test run does, so the volumes
// created next are likely to be placed on it.
void leave_junk_on_heap(const std::vector<char> &junk, size_t blocks = 256)
{
    std::vector<void *> freed;
    for (size_t i = 0; i < blocks; ++ i) {
        freed.push_back(::operator new(sizeof(ModelVolume)));
        std::memcpy(freed.back(), junk.data(), sizeof(ModelVolume));
    }
    for (void *block : freed)
        ::operator delete(block);
}

} // namespace

// The matrix was left uninitialized. ModelVolume::get_convex_hull_2d() decomposes it into rotation and scale to see
// whether the cached hull still fits, and Eigen's SVD never returns for some of the junk it can hold: a test run, or the
// application validating a print, then hung with one busy thread.
TEST_CASE("A new volume starts with a defined matrix for its cached 2D hull", "[Model][ConvexHull][Regression]")
{
    leave_junk_on_heap(std::vector<char>(sizeof(ModelVolume), char(0x5a)));

    Model        model;
    ModelObject *object = model.add_object();
    for (size_t i = 0; i < 16; ++ i)
        object->add_volume(make_cube(10., 10., 2.));
    object->add_instance();
    object->add_volume(*object->volumes.front());
    object->add_volume(*object->volumes.front(), make_cube(5., 5., 2.));
    const Model copy = model; // what Print::apply() makes

    // The hull is asked for only after this check: with junk in the matrix it may never come.
    for (const Model *m : { &const_cast<const Model &>(model), &copy })
        for (const ModelVolume *volume : m->objects.front()->volumes)
            REQUIRE((volume->*cached_hull_matrix()).matrix() == Transform3d::Identity().matrix());

    const Polygon hull = copy.objects.front()->convex_hull_2d(Transform3d::Identity());
    CHECK(hull.area() == Approx(100. / (SCALING_FACTOR * SCALING_FACTOR)));
}
