#ifndef slic3r_GUI_SkipObjectsSample_hpp_
#define slic3r_GUI_SkipObjectsSample_hpp_

// Skip objects: a sample plate for the desktop's Skip objects window, so the window can be looked at
// (a GUI self-check through the MCP tool skip_objects_sample, a screenshot at high DPI) without a
// printer that is printing. Nothing here reaches a printer, the hub's control route or the network.
//
// The sample is a printer the hub's shared calls answer for, with the printer's own read stubbed: a
// Moonraker printer's reading goes through SkipObjects::objects_call / skip_call, a Bambu job through
// SkipObjects::Bambu::objects_call / skip_call. So the window gets the very bodies and refusals a real
// printer's route would give (ids, display names, would_skip_all, labels_off, not_printing), and a
// skip marks the objects in the sample's own memory only.
//
// The plate: eight objects on a 256 x 256 mm bed. One skipped already, one printing now (Moonraker
// only: a Bambu printer doesn't say which), one with no outline (a dot), a small one inside a bigger
// one's outline, a long name, a non-ASCII name, and two copies of one object.

#include "SkipObjects.hpp"
#include "SkipObjectsDesk.hpp"

#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace SkipObjects { namespace Desk { namespace Sample {

enum class Kind { Moonraker, Bambu };
// Printing: objects can be skipped. NotPrinting: a 200 with can_skip false (the objects still listed).
// LabelsOff: printing a file sliced without object labels, the route's 409 labels_off.
enum class Mode { Printing, NotPrinting, LabelsOff };

struct Options
{
    Kind kind { Kind::Moonraker };
    Mode mode { Mode::Printing };
};

// "moonraker" / "bambu", "printing" / "not_printing" / "labels_off". False for any other word.
bool        kind_of(const std::string& word, Kind& out);
bool        mode_of(const std::string& word, Mode& out);
std::string kind_name(Kind k);
std::string mode_name(Mode m);

// The bed every sample plate uses: 0..256 in x and y.
constexpr double BED_MM = 256.0;
// How many objects the plate has.
constexpr int    OBJECTS = 8;

class Plate
{
public:
    explicit Plate(const Options& options = Options());
    Plate(const Plate&)            = delete;
    Plate& operator=(const Plate&) = delete;

    const Options& options() const { return m_options; }
    // The hub id and the name the window is opened with.
    std::string printer_id() const;
    std::string printer_name() const;

    // GET /api/printers/{id}/objects as RemoteControl::objects answers it: the status and the body.
    std::pair<int, std::string> objects() const;
    // parse_view of objects().
    View                        view() const;
    // action=skip_objects as RemoteAccess::monitor_skip_objects answers it: the form's checks
    // (check_form, confirm given), the route's checks against the plate (unknown, already skipped,
    // every object left, not printing, labels off), then 200 {job} with the objects marked skipped in
    // this plate. A refusal is the route's {error, code, message} and marks nothing.
    std::pair<int, std::string> skip(const std::vector<std::string>& ids);

    // Any thread: every call above holds the plate's lock.

private:
    Options                    m_options;
    mutable std::mutex         m_mutex;
    // Moonraker: what the printer reads as.
    Reading                    m_reading;
    // Bambu: the job and the printer's push.
    Bambu::Job                 m_job;
    Bambu::Push                m_push;
    int                        m_next_job { 1 };
};

}}}}} // namespace Slic3r::GUI::SkipObjects::Desk::Sample

#endif // slic3r_GUI_SkipObjectsSample_hpp_
