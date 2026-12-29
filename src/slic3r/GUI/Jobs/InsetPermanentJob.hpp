#ifndef slic3r_GUI_InsetPermanentJob_hpp_
#define slic3r_GUI_InsetPermanentJob_hpp_

// "Make permanent" of the Inset tool, the background half. The pockets are worked out on copies of the objects; finalize() asks the
// user and changes the model in one undo step.

#include "Job.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/ObjectID.hpp"
#include "libslic3r/PaintedInsetPermanent.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI {

class Plater;

class InsetPermanentJob : public Job
{
public:
    // What to do: the painted objects, and of a single one which of its parts, by index (all of them when empty).
    struct Request
    {
        std::vector<ObjectID> objects;
        std::vector<size_t>   parts;
        // Ask and show nothing, only call `report`.
        bool                  quiet{ false };
    };
    struct Report
    {
        bool                     done{ false };
        std::string              error; // empty when the user said no
        int                      made{ 0 };
        std::vector<std::string> differences;
        std::string              warning; // to show after the cut
    };
    using ReportFn = std::function<void(const Report &)>;

    InsetPermanentJob(Plater &plater, const Request &request, ReportFn report);

    void process(Ctl &ctl) override;
    void finalize(bool canceled, std::exception_ptr &eptr) override;

private:
    struct Item
    {
        ObjectID                id;
        std::string             name;
        std::vector<size_t>     state; // of the object when the job began
        const ModelObject      *copy{ nullptr };
        std::vector<ObjectID>   parts; // of the copy
        PaintedInset::Permanent result;
    };
    // Where the objects are now, empty if one of them is gone or was changed.
    std::vector<size_t> find() const;
    Report              apply();

    Plater            &m_plater;
    Model              m_model; // with the copies
    DynamicPrintConfig m_config;
    std::vector<Item>  m_items;
    bool               m_quiet;
    ReportFn           m_report;
};

// Starts it. False when the application is busy with something else, or nothing is painted.
bool make_insets_permanent(Plater &plater, const InsetPermanentJob::Request &request, InsetPermanentJob::ReportFn report = {});

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_InsetPermanentJob_hpp_
