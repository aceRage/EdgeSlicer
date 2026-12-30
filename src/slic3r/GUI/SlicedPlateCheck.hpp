#pragma once

#include <string>
#include <vector>

// Whether a sliced plate still is what the project and the settings say, asked where a plate is selected and right before
// its G-code leaves the program. No GUI types here: the tests drive it with a fake project.
namespace Slic3r { namespace GUI { namespace SlicedPlate {

// Print::apply() says only once that it threw something away: whoever does not mark the plate then loses the news, and the
// next apply() finds nothing to do. So the G-code step itself is asked too. A sliced file that is open (.gcode or
// .gcode.3mf) has G-code and no project behind it: it never gets outdated.
inline bool outdated_after_apply(bool sliced, bool apply_invalidated, bool gcode_step_done, bool sliced_file_open)
{
    return sliced && !sliced_file_open && (apply_invalidated || !gcode_step_done);
}

enum class Verdict {
    Ready,
    NotSliced,
    Outdated, // was sliced, and something it depends on changed since
    Slicing,  // the slicer is at work: nothing can be checked now
};

struct Check
{
    Verdict          verdict{Verdict::Ready};
    std::vector<int> plates; // 0-based: the plates that are not sliced, or outdated

    bool ready() const { return verdict == Verdict::Ready; }
};

// Project: bool sliced_file_open(), bool slicing(), bool sliced(int plate), bool finds_outdated(int plate). The last one
// applies the project to a sliced plate, and marks the plate as not sliced when that throws its G-code away.
// Every plate is looked at even after one was refused, so that all of them are named and marked at once.
template<class Project> Check check(Project &project, const std::vector<int> &plates)
{
    if (project.sliced_file_open())
        return {};
    if (project.slicing())
        return {Verdict::Slicing, {}};
    std::vector<int> not_sliced, outdated;
    for (int plate : plates) {
        if (!project.sliced(plate))
            not_sliced.push_back(plate);
        else if (project.finds_outdated(plate))
            outdated.push_back(plate);
    }
    if (!outdated.empty())
        return {Verdict::Outdated, outdated};
    if (!not_sliced.empty())
        return {Verdict::NotSliced, not_sliced};
    return {};
}

// "2, 3": the plates as the person counts them.
inline std::string plate_numbers(const std::vector<int> &plates)
{
    std::string out;
    for (int plate : plates)
        out += (out.empty() ? "" : ", ") + std::to_string(plate + 1);
    return out;
}

// The answer to a phone, a script or a command, which are in English. The phone app shows it as it is, with a capital
// letter and a full stop added.
inline std::string remote_refusal(const Check &check)
{
    const bool several = check.plates.size() > 1;
    switch (check.verdict) {
    case Verdict::Ready: return {};
    case Verdict::Slicing: return "the slicer is slicing";
    case Verdict::NotSliced: return "this plate is not sliced; slice it first";
    case Verdict::Outdated:
        return (several ? "plates " : "plate ") + plate_numbers(check.plates) + " changed since " +
               (several ? "they were sliced; slice them again first" : "it was sliced; slice it again first");
    }
    return {};
}

}}} // namespace Slic3r::GUI::SlicedPlate
