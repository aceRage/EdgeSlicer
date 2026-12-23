#include "SkipObjectsSample.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <memory>

namespace Slic3r { namespace GUI { namespace SkipObjects { namespace Desk { namespace Sample {

using nlohmann::json;

// File-local, in a named namespace: the GUI library is a unity build.
namespace sample_detail {

constexpr double PI = 3.14159265358979323846;

// One object of the plate, as each kind of printer names it.
struct Entry
{
    const char*        moonraker_id; // Klipper's label: <BASE>_ID_<n>_COPY_<m>, upper-cased
    int                identify_id;  // Bambu's slice_info identify_id
    const char*        bambu_name;   // the name slice_info carries
    Point              center;
    std::vector<Point> outline;      // empty: no outline (a dot at the centre)
};

std::vector<Point> rect(double x0, double y0, double x1, double y1) { return { { x0, y0 }, { x1, y0 }, { x1, y1 }, { x0, y1 } }; }

std::vector<Point> ring(double cx, double cy, double r, int sides)
{
    std::vector<Point> out;
    for (int i = 0; i < sides; ++i) {
        const double a = 2 * PI * i / sides + PI / sides;
        out.push_back({ std::round((cx + r * std::cos(a)) * 100) / 100, std::round((cy + r * std::sin(a)) * 100) / 100 });
    }
    return out;
}

const std::vector<Entry>& plate()
{
    static const std::vector<Entry> entries = {
        // Skipped already.
        { "BENCHY_ID_0_COPY_0", 75, "3DBenchy", { 40, 200 }, { { 25, 192 }, { 55, 192 }, { 60, 200 }, { 55, 208 }, { 25, 208 } } },
        // Printing now (Moonraker).
        { "CALIBRATION_CUBE_ID_1_COPY_0", 114, "Calibration cube", { 100, 200 }, rect(90, 190, 110, 210) },
        // Its copy: "(2)".
        { "CALIBRATION_CUBE_ID_1_COPY_1", 153, "Calibration cube", { 140, 200 }, rect(130, 190, 150, 210) },
        // A big outline with a small object inside it.
        { "RING_ID_2_COPY_0", 192, "Ring", { 80, 100 }, ring(80, 100, 45, 8) },
        { "PIN_ID_3_COPY_0", 231, "Pin", { 80, 100 }, rect(74, 94, 86, 106) },
        // No outline: a dot.
        { "SPACER_ID_4_COPY_0", 270, "Spacer", { 200, 60 }, {} },
        // A long name.
        { "RASPBERRY_PI_4_CASE_BOTTOM_WITH_VENTILATION_SLOTS_AND_CABLE_CLIPS_ID_5_COPY_0", 309,
          "Raspberry Pi 4 case - bottom with ventilation slots and cable clips", { 195, 135 }, rect(150, 110, 240, 160) },
        // Not ASCII.
        { "\xE9\xBD\xBF\xE8\xBD\xAE_GEAR_ID_6_COPY_0", 348, "Zahnrad \xC3\x98" "20 \xE2\x80\x93 gr\xC3\xBCn \xE9\xBD\xBF\xE8\xBD\xAE", { 200, 215 },
          ring(200, 215, 22, 6) },
    };
    return entries;
}

const char* const SKIPPED_ID    = "BENCHY_ID_0_COPY_0";
const int         SKIPPED_BAMBU = 75;
const char* const CURRENT_ID    = "CALIBRATION_CUBE_ID_1_COPY_0";

Bed sample_bed()
{
    Bed b;
    b.known = true;
    b.min   = { 0, 0 };
    b.max   = { BED_MM, BED_MM };
    return b;
}

} // namespace sample_detail

bool kind_of(const std::string& word, Kind& out)
{
    if (word == "moonraker") out = Kind::Moonraker;
    else if (word == "bambu") out = Kind::Bambu;
    else return false;
    return true;
}

bool mode_of(const std::string& word, Mode& out)
{
    if (word == "printing") out = Mode::Printing;
    else if (word == "not_printing") out = Mode::NotPrinting;
    else if (word == "labels_off") out = Mode::LabelsOff;
    else return false;
    return true;
}

std::string kind_name(Kind k) { return k == Kind::Bambu ? "bambu" : "moonraker"; }

std::string mode_name(Mode m) { return m == Mode::NotPrinting ? "not_printing" : m == Mode::LabelsOff ? "labels_off" : "printing"; }

Plate::Plate(const Options& options) : m_options(options)
{
    using namespace sample_detail;
    const bool labels = options.mode != Mode::LabelsOff;
    if (options.kind == Kind::Moonraker) {
        m_reading.state          = options.mode == Mode::NotPrinting ? "complete" : "printing";
        m_reading.bed            = sample_bed();
        m_reading.skip.supported = true;
        if (labels) {
            for (const Entry& e : plate()) {
                Object o;
                o.id         = e.moonraker_id;
                o.has_center = true;
                o.center     = e.center;
                o.polygon    = e.outline;
                m_reading.skip.objects.push_back(std::move(o));
            }
            m_reading.skip.excluded = { SKIPPED_ID };
            if (options.mode == Mode::Printing) m_reading.skip.current = CURRENT_ID;
        }
    } else {
        m_job.plate         = 1;
        m_job.label_objects = labels;
        m_job.bed           = sample_bed();
        if (labels) {
            m_job.has_footprints = true;
            for (const Entry& e : plate()) {
                Bambu::SliceObject o;
                o.identify_id = e.identify_id;
                o.name        = e.bambu_name;
                m_job.objects.push_back(o);
                // A footprint is the hull of the object's extrusions; a tiny one's is a single point,
                // which the window draws as a dot.
                m_job.footprints[e.identify_id] = e.outline.empty() ? std::vector<Point>{ e.center } : e.outline;
            }
        }
        m_push.dev_id       = "sample-bambu";
        m_push.name         = "Sample Bambu printer";
        m_push.found        = true;
        m_push.online       = true;
        m_push.connected    = true;
        m_push.supported    = true;
        m_push.print_status = options.mode == Mode::NotPrinting ? "FINISH" : "RUNNING";
        m_push.subtask_name = "Sample plate";
        m_push.gcode_file   = "/data/Metadata/plate_1.gcode";
        m_push.plate        = 1;
        if (labels) m_push.skipped = { SKIPPED_BAMBU };
    }
}

std::string Plate::printer_id() const { return m_options.kind == Kind::Bambu ? "sample-bambu" : "sample-moonraker"; }

std::string Plate::printer_name() const { return m_options.kind == Kind::Bambu ? "Sample Bambu printer" : "Sample Klipper printer"; }

std::pair<int, std::string> Plate::objects() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_options.kind == Kind::Bambu) {
        const json who = json{ { "id", printer_id() }, { "name", printer_name() }, { "kind", "bambu" } };
        const Bambu::Job job = m_job;
        const Bambu::ObjectsAnswer a = Bambu::objects_call(who, m_push, [&job](const Bambu::Push&, bool) {
            return std::make_shared<const Bambu::Job>(job);
        });
        return { a.status, a.body.dump() };
    }
    const json      who     = json{ { "id", printer_id() }, { "name", printer_name() }, { "kind", "printhost" } };
    const Reading   reading = m_reading;
    const Answer    a       = objects_call(who, [&reading](Reading& out) {
        out = reading;
        return Refusal();
    });
    return { a.status, a.body.dump() };
}

View Plate::view() const
{
    const std::pair<int, std::string> a = objects();
    return parse_view(a.first, a.second);
}

std::pair<int, std::string> Plate::skip(const std::vector<std::string>& ids)
{
    std::string csv;
    for (size_t i = 0; i < ids.size(); ++i) csv += (i ? "," : "") + ids[i];
    std::vector<std::string> checked;
    Refusal                  r = check_form(csv, true, checked);
    if (r.refused()) return { r.status, error_json(r).dump() };

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_options.kind == Kind::Bambu) {
        const Bambu::Job job = m_job;
        std::vector<int> out;
        r = Bambu::skip_call(checked, m_push, [&job](const Bambu::Push&, bool) { return std::make_shared<const Bambu::Job>(job); }, out);
        if (r.refused()) return { r.status, error_json(r).dump() };
        for (int id : out)
            if (std::find(m_push.skipped.begin(), m_push.skipped.end(), id) == m_push.skipped.end()) m_push.skipped.push_back(id);
    } else {
        const Reading            current = m_reading;
        Reading                  reading;
        std::vector<std::string> named;
        r = skip_call(checked, [&current](Reading& out) {
            out = current;
            return Refusal();
        }, reading, named);
        if (r.refused()) return { r.status, error_json(r).dump() };
        State& s = m_reading.skip;
        for (const std::string& id : named) s.excluded.push_back(id);
        // Klipper moves on to the next object it prints once the one printing now is excluded.
        if (!s.current.empty() && s.is_excluded(s.current)) {
            s.current.clear();
            for (const Object& o : s.objects)
                if (!s.is_excluded(o.id)) {
                    s.current = o.id;
                    break;
                }
        }
    }
    const json j = json{ { "job", m_next_job++ }, { "printer", printer_name() }, { "dry_run", false }, { "sample", true } };
    return { 200, j.dump() };
}

}}}}} // namespace Slic3r::GUI::SkipObjects::Desk::Sample
