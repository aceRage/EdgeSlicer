#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Ops {

// What the app told the person about a plate: the errors and warnings of the check before a slice
// (Print::validate), of the app's own checks beside it, and the error a slice ended with. Free of wx
// and of Plater, so it is unit-tested. Bookkeeping for the MCP commands: Plater notes a problem where
// it shows its notification and drops it where it takes the notification away.

// What a problem points at, as the notification's "Jump to" link does. Objects and instances are
// named by ObjectID::id, which outlives a move in the object list.
struct ProblemTarget
{
    std::vector<std::size_t> objects;     // ModelObjects
    std::size_t              instance = 0; // the ModelInstance of the one object, 0 for none
    std::string              setting;     // "key", or "key@T2" for one nozzle's own process

    bool empty() const { return objects.empty() && setting.empty(); }
    bool operator==(const ProblemTarget& other) const
    {
        return objects == other.objects && instance == other.instance && setting == other.setting;
    }
};

struct PlateProblem
{
    bool          error = false; // an error keeps the plate from slicing; otherwise a warning
    std::string   text;
    ProblemTarget target;
};

// The problems of one plate. PartPlateList keeps them by the plate's key, so they go with it when
// plates are moved and outlive an undo, which rebuilds the plates; not saved.
class PlateProblems
{
public:
    // The outcome of a validation: replaces what the validation before it said. `error` without a text is none.
    void set_validation(PlateProblem error, std::vector<PlateProblem> warnings, std::uint64_t revision);
    // One of the app's own checks, by name (mixed temperatures, cold plate ...): an empty text clears it.
    void set_check(const std::string& name, PlateProblem problem);
    // The error the plate's last slice ended with.
    void set_slice_error(PlateProblem error);
    void clear_slice_error() { m_slice_error.reset(); }
    // The plate is empty: checked, and nothing to say.
    void clear(std::uint64_t revision);
    // Nothing the plate depends on had changed at `revision`: what is noted still holds then.
    void confirm(std::uint64_t revision)
    {
        if (m_checked)
            m_revision = revision;
    }

    // Whether the app has checked the plate since it exists.
    bool checked() const { return m_checked; }
    // The content revision (Plater::content_revision) the plate was last known unchanged at.
    std::uint64_t revision() const { return m_revision; }

    const std::optional<PlateProblem>& validation_error() const { return m_validation_error; }
    const std::vector<PlateProblem>&   validation_warnings() const { return m_validation_warnings; }
    const std::optional<PlateProblem>& slice_error() const { return m_slice_error; }
    // Errors first, then warnings, each in the order the checks came in.
    std::vector<PlateProblem> checks() const;
    // What keeps the plate from slicing: the validation error, else the first error of the app's own checks.
    std::optional<PlateProblem> blocker() const;

private:
    std::optional<PlateProblem>                       m_validation_error;
    std::vector<PlateProblem>                         m_validation_warnings;
    std::vector<std::pair<std::string, PlateProblem>> m_checks;
    std::optional<PlateProblem>                       m_slice_error;
    bool                                              m_checked  = false;
    std::uint64_t                                     m_revision = 0;
};

}}} // namespace Slic3r::GUI::Ops
