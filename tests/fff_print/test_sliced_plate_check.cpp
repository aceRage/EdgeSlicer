#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/GUI/SlicedPlateCheck.hpp"

#include "test_data.hpp"

#include <array>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::GUI;
using SlicedPlate::Verdict;

namespace {

// A project of two plates as the plater keeps it: one model and one config, a Print and the G-code of the last slice for
// each plate, and the flag that says the slice counts.
struct TwoPlates
{
    Model                    model;
    DynamicPrintConfig       config = DynamicPrintConfig::full_print_config();
    std::array<Print, 2>     prints;
    std::array<std::string, 2> gcode;
    std::array<bool, 2>      valid{false, false};
    bool                     file_open{false};
    bool                     running{false};
    int                      applied{0};

    TwoPlates()
    {
        ModelObject *object = model.add_object();
        object->name        = "cube.stl";
        object->add_volume(make_cube(10, 10, 2));
        object->add_instance()->set_offset(Vec3d(50, 50, 0));
        object->ensure_on_bed();
        config.set_deserialize_strict({{"layer_height", 0.2}, {"initial_layer_print_height", 0.2}, {"skirt_loops", 0}});
    }
    void slice(int plate)
    {
        prints[plate].apply(model, config);
        gcode[plate] = Test::gcode(prints[plate]);
        valid[plate] = true;
    }
    // What selecting a plate did in the Preview: the project is applied, and nobody looks at the answer.
    Print::ApplyStatus apply_unseen(int plate) { return prints[plate].apply(model, config); }

    // The project SlicedPlate::check() asks, with the plater's answers.
    bool sliced_file_open() const { return file_open; }
    bool slicing() const { return running; }
    bool sliced(int plate) const { return valid[plate]; }
    bool finds_outdated(int plate)
    {
        ++applied;
        const Print::ApplyStatus status = prints[plate].apply(model, config);
        const bool outdated = SlicedPlate::outdated_after_apply(valid[plate], (status & PrintBase::APPLY_STATUS_INVALIDATED) != 0,
                                                                prints[plate].finished(), file_open);
        if (outdated)
            valid[plate] = false;
        return outdated;
    }
    // Every way out: the G-code that leaves the program, "" when it was refused.
    std::string send(int plate) { return SlicedPlate::check(*this, {plate}).ready() ? gcode[plate] : std::string(); }
};

} // namespace

TEST_CASE("A plate's old G-code does not leave the program after a change", "[SlicedPlate]")
{
    TwoPlates project;
    project.slice(0);
    project.slice(1);
    const std::string old = project.gcode[1];
    REQUIRE_FALSE(old.empty());
    REQUIRE(project.send(1) == old);

    SECTION("a setting changed and nobody applied it to the plate")
    {
        project.config.set_deserialize_strict("wall_loops", "5");
        CHECK(project.send(1).empty());
    }
    SECTION("the model changed")
    {
        project.model.objects.front()->instances.front()->set_offset(Vec3d(80, 50, 0));
        CHECK(project.send(1).empty());
    }
    SECTION("an apply nobody looked at came before")
    {
        project.config.set_deserialize_strict("wall_loops", "5");
        const Print::ApplyStatus first = project.apply_unseen(1);
        CHECK(first == PrintBase::APPLY_STATUS_INVALIDATED);
        // This is why the apply's answer alone is not enough.
        const Print::ApplyStatus second = project.apply_unseen(1);
        CHECK(second != PrintBase::APPLY_STATUS_INVALIDATED);
        CHECK(project.send(1).empty());
    }
    CHECK_FALSE(project.valid[1]);

    project.slice(1);
    const std::string again = project.send(1);
    CHECK_FALSE(again.empty());
    CHECK(again != old);
}

TEST_CASE("Plates that did not change keep their slice, and all outdated ones are named", "[SlicedPlate]")
{
    TwoPlates project;
    project.slice(0);
    project.slice(1);

    CHECK(SlicedPlate::check(project, {0, 1}).ready());
    CHECK(SlicedPlate::check(project, {0, 1}).ready());
    CHECK(project.valid[0]);
    CHECK(project.valid[1]);

    project.config.set_deserialize_strict("wall_loops", "5");
    project.slice(0);
    SlicedPlate::Check check = SlicedPlate::check(project, {0, 1});
    CHECK(check.verdict == Verdict::Outdated);
    CHECK(check.plates == std::vector<int>{1});
    CHECK(project.valid[0]);

    // Marked by now, so it counts as a plate that is not sliced.
    check = SlicedPlate::check(project, {0, 1});
    CHECK(check.verdict == Verdict::NotSliced);
    CHECK(check.plates == std::vector<int>{1});

    project.slice(1);
    project.config.set_deserialize_strict("wall_loops", "2");
    check = SlicedPlate::check(project, {0, 1});
    CHECK(check.verdict == Verdict::Outdated);
    CHECK(check.plates == std::vector<int>{0, 1});
}

TEST_CASE("A sliced file that is open and a running slicer are not compared with the project", "[SlicedPlate]")
{
    TwoPlates project;
    project.gcode[0] = "G1 X0";
    project.valid[0] = true; // a .gcode.3mf: G-code, and a Print that never sliced
    project.file_open = true;
    CHECK(project.send(0) == "G1 X0");
    CHECK(project.valid[0]);
    CHECK(project.applied == 0);

    project.file_open = false;
    project.running   = true;
    const SlicedPlate::Check check = SlicedPlate::check(project, {0});
    CHECK(check.verdict == Verdict::Slicing);
    CHECK(project.applied == 0);

    CHECK_FALSE(SlicedPlate::outdated_after_apply(true, true, false, true));
    CHECK_FALSE(SlicedPlate::outdated_after_apply(false, true, false, false));
    CHECK_FALSE(SlicedPlate::outdated_after_apply(true, false, true, false));
    CHECK(SlicedPlate::outdated_after_apply(true, true, true, false));
    CHECK(SlicedPlate::outdated_after_apply(true, false, false, false));
}

TEST_CASE("The answer to a phone names the plate and says to slice again", "[SlicedPlate]")
{
    CHECK(SlicedPlate::remote_refusal({}).empty());
    CHECK(SlicedPlate::remote_refusal({Verdict::Outdated, {1}}) == "plate 2 changed since it was sliced; slice it again first");
    CHECK(SlicedPlate::remote_refusal({Verdict::Outdated, {0, 2}}) == "plates 1, 3 changed since they were sliced; slice them again first");
    CHECK(SlicedPlate::remote_refusal({Verdict::Slicing, {}}) == "the slicer is slicing");
    CHECK_FALSE(SlicedPlate::remote_refusal({Verdict::NotSliced, {0}}).empty());
}
