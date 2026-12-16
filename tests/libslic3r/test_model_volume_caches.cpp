#include <catch2/catch.hpp>
#include <algorithm>
#include <cstddef>
#include <functional>
#include <thread>
#include <vector>
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Model.hpp"

using namespace Slic3r;

// OrcaSlicer #17335: the PrintObjects made from one ModelObject (one per distinct instance transformation) run their
// slicing steps together and ask the volumes they share the same questions at once. The lazily filled caches behind
// those questions are filled under a lock. Without it the answers still agree on most runs (ThreadSanitizer is what
// reports the race); these check that the answers do not change.

namespace {

// Two 10 mm cubes 20 mm apart in one mesh: a part that can be split.
TriangleMesh two_cubes()
{
    TriangleMesh mesh  = make_cube(10., 10., 10.);
    TriangleMesh other = make_cube(10., 10., 10.);
    other.translate(30.f, 0.f, 0.f);
    mesh.merge(other);
    return mesh;
}

template<typename Ask>
std::vector<Ask> run_on_threads(size_t count, const std::function<Ask()> &ask)
{
    std::vector<Ask>         answers(count);
    std::vector<std::thread> threads;
    for (size_t i = 0; i < count; ++ i)
        threads.emplace_back([&answers, &ask, i] { answers[i] = ask(); });
    for (std::thread &thread : threads)
        thread.join();
    return answers;
}

} // namespace

TEST_CASE("A part asked from several threads at once whether it can be split answers the same for all", "[Model]")
{
    Model              model;
    ModelObject       *object = model.add_object();
    const ModelVolume *volume = object->add_volume(two_cubes());

    const std::vector<char> answers = run_on_threads<char>(8, [volume] { return char(volume->is_splittable() ? 1 : 0); });
    CHECK(std::all_of(answers.begin(), answers.end(), [](char answer) { return answer == 1; }));
    // The cached answer, asked again.
    CHECK(volume->is_splittable());
}

TEST_CASE("A part asked from several threads at once for its filaments answers the same for all", "[Model]")
{
    // EdgeSlicer: ModelVolume::get_extruders() caches the painted filaments by the paint's timestamp; the multi-material
    // segmentation of each PrintObject asks it while slicing.
    Model        model;
    ModelObject *object = model.add_object();
    ModelVolume *volume = object->add_volume(TriangleMesh(its_make_cube(10., 10., 10.)));
    volume->config.set("extruder", 2);

    const std::vector<std::vector<int>> answers = run_on_threads<std::vector<int>>(8, [volume] { return volume->get_extruders(); });
    for (const std::vector<int> &answer : answers)
        CHECK(answer == std::vector<int>{ 2 });
    CHECK(volume->get_extruders() == std::vector<int>{ 2 });
}
