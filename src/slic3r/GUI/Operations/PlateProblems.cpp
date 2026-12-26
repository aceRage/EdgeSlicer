#include "PlateProblems.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Ops {

void PlateProblems::set_validation(PlateProblem error, std::vector<PlateProblem> warnings, std::uint64_t revision)
{
    m_validation_error.reset();
    if (!error.text.empty()) {
        error.error        = true;
        m_validation_error = std::move(error);
    }
    warnings.erase(std::remove_if(warnings.begin(), warnings.end(), [](const PlateProblem& w) { return w.text.empty(); }), warnings.end());
    for (PlateProblem& warning : warnings)
        warning.error = false;
    m_validation_warnings = std::move(warnings);
    m_checked             = true;
    m_revision            = revision;
}

void PlateProblems::set_check(const std::string& name, PlateProblem problem)
{
    const auto it = std::find_if(m_checks.begin(), m_checks.end(), [&name](const auto& check) { return check.first == name; });
    if (problem.text.empty()) {
        if (it != m_checks.end())
            m_checks.erase(it);
    } else if (it != m_checks.end())
        it->second = std::move(problem);
    else
        m_checks.emplace_back(name, std::move(problem));
}

void PlateProblems::set_slice_error(PlateProblem error)
{
    error.error   = true;
    m_slice_error = std::move(error);
}

void PlateProblems::clear(std::uint64_t revision)
{
    m_validation_error.reset();
    m_validation_warnings.clear();
    m_checks.clear();
    m_slice_error.reset();
    m_checked  = true;
    m_revision = revision;
}

std::vector<PlateProblem> PlateProblems::checks() const
{
    std::vector<PlateProblem> out;
    for (const bool errors : {true, false})
        for (const auto& check : m_checks)
            if (check.second.error == errors)
                out.push_back(check.second);
    return out;
}

std::optional<PlateProblem> PlateProblems::blocker() const
{
    if (m_validation_error)
        return m_validation_error;
    for (const auto& check : m_checks)
        if (check.second.error)
            return check.second;
    return std::nullopt;
}

}}} // namespace Slic3r::GUI::Ops
