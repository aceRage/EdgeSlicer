#include "WorkListPage.hpp"
#include "WorkList.hpp"
#include "WorkListDispatch.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include <boost/nowide/fstream.hpp>

#include "libslic3r/LocalesUtils.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/miniz_extension.hpp"

namespace Slic3r {
namespace WorkListPage {

using json = nlohmann::json;

static bool parse_rev(const std::string& s, long long& out)
{
    if (s.empty() || s.size() > 18) return false;
    for (char c : s)
        if (c < '0' || c > '9') return false;
    out = std::atoll(s.c_str());
    return true;
}

static bool plain_id(const std::string& s) { return WorkList::valid_job_id(s); }

Message parse_message(const std::string& raw)
{
    Message m;
    if (raw.size() > 64 * 1024) return m;
    if (raw == "worklist_get") { m.kind = Message::Kind::Get; return m; }
    if (raw == "worklist_history") { m.kind = Message::Kind::History; return m; }
    if (raw == "worklist_pause:0" || raw == "worklist_pause:1") {
        m.kind   = Message::Kind::Pause;
        m.paused = raw.back() == '1';
        return m;
    }
    if (raw.compare(0, 15, "worklist_plate:") == 0) {
        const std::string id = raw.substr(15);
        if (!WorkList::valid_target_id(id)) return m;
        m.kind = Message::Kind::Plate;
        m.id   = id;
        return m;
    }
    if (raw == "worklist_add_files") { m.kind = Message::Kind::AddFiles; return m; }
    // PR 4: files are being dragged in from outside: the panel lays its drop target over the page.
    if (raw == "worklist_drag") { m.kind = Message::Kind::Drag; return m; }
    if (raw.compare(0, 19, "worklist_add_files:") == 0) {
        const std::string id = raw.substr(19);
        if (!WorkList::valid_target_id(id)) return m;
        m.kind = Message::Kind::AddFiles;
        m.id   = id;
        return m;
    }
    if (raw.compare(0, 14, "worklist_move:") == 0) {
        // <rev>:<id>:<before>
        const std::string rest = raw.substr(14);
        const size_t      a    = rest.find(':');
        if (a == std::string::npos) return m;
        const size_t b = rest.find(':', a + 1);
        if (b == std::string::npos) return m;
        long long rev = 0;
        if (!parse_rev(rest.substr(0, a), rev)) return m;
        const std::string id = rest.substr(a + 1, b - a - 1), before = rest.substr(b + 1);
        if (!plain_id(id) || (!before.empty() && !plain_id(before)) || id == before) return m;
        m.kind   = Message::Kind::Move;
        m.rev    = rev;
        m.id     = id;
        m.before = before;
        return m;
    }
    if (raw.compare(0, 16, "worklist_remove:") == 0) {
        const std::string rest = raw.substr(16);
        const size_t      a    = rest.find(':');
        if (a == std::string::npos) return m;
        long long rev = 0;
        if (!parse_rev(rest.substr(0, a), rev) || !plain_id(rest.substr(a + 1))) return m;
        m.kind = Message::Kind::Remove;
        m.rev  = rev;
        m.id   = rest.substr(a + 1);
        return m;
    }
    if (raw.compare(0, 14, "worklist_edit:") == 0) {
        const json j = json::parse(raw.substr(14), nullptr, false);
        if (j.is_discarded() || !j.is_object()) return m;
        if (!j.contains("id") || !j["id"].is_string() || !plain_id(j["id"].get<std::string>())) return m;
        if (!j.contains("rev") || !j["rev"].is_number_integer() || j["rev"].get<long long>() < 0) return m;
        json body = { { "rev", j["rev"] } };
        // Only what the tab edits. Never a state, a mapping or a payload. PR 7: the start rule.
        if (j.contains("start")) {
            if (!j["start"].is_string() || (j["start"] != "manual" && j["start"] != "auto")) return m;
            body["start"] = j["start"];
        }
        if (j.contains("hold")) {
            if (!j["hold"].is_boolean()) return m;
            body["hold"] = j["hold"];
        }
        if (j.contains("note")) {
            if (!j["note"].is_string() || j["note"].get<std::string>().size() > 1000) return m;
            body["note"] = j["note"];
        }
        if (j.contains("not_before")) {
            if (!j["not_before"].is_number_integer() || j["not_before"].get<long long>() < 0) return m;
            body["not_before"] = j["not_before"];
        }
        if (j.contains("target")) {
            const json& t = j["target"];
            if (!t.is_object() || t.size() != 1) return m;
            if (t.contains("printer")) {
                if (!t["printer"].is_string() || !WorkList::valid_target_id(t["printer"].get<std::string>())) return m;
            } else if (t.contains("model")) {
                if (!t["model"].is_string() || t["model"].get<std::string>().empty() || t["model"].get<std::string>().size() > 200)
                    return m;
            } else {
                return m;
            }
            body["target"] = t;
        }
        if (body.size() == 1) return m; // nothing to change
        m.kind = Message::Kind::Edit;
        m.id   = j["id"].get<std::string>();
        m.rev  = j["rev"].get<long long>();
        m.body = body;
        return m;
    }
    // PR 5. <rev>:<id> forms.
    for (const auto& [prefix, kind] : { std::pair<const char*, Message::Kind>{ "worklist_handoff:", Message::Kind::HandOff },
                                        { "worklist_requeue:", Message::Kind::Requeue },
                                        { "worklist_printed:", Message::Kind::Printed } }) {
        const size_t n = std::strlen(prefix);
        if (raw.compare(0, n, prefix) != 0) continue;
        const std::string rest = raw.substr(n);
        const size_t      a    = rest.find(':');
        long long         rev  = 0;
        if (a == std::string::npos || !parse_rev(rest.substr(0, a), rev) || !plain_id(rest.substr(a + 1))) return m;
        m.kind = kind;
        m.rev  = rev;
        m.id   = rest.substr(a + 1);
        return m;
    }
    // PR 7: a lane resumed after a failure: <rev>:<printer id> (the id may carry colons).
    if (raw.compare(0, 16, "worklist_resume:") == 0) {
        const std::string rest = raw.substr(16);
        const size_t      a    = rest.find(':');
        long long         rev  = 0;
        if (a == std::string::npos || !parse_rev(rest.substr(0, a), rev) || !WorkList::valid_target_id(rest.substr(a + 1))) return m;
        m.kind = Message::Kind::Resume;
        m.rev  = rev;
        m.id   = rest.substr(a + 1);
        m.body = { { "rev", rev } };
        return m;
    }
    // PR 7: a printer's auto-start switch.
    if (raw.compare(0, 14, "worklist_rule:") == 0) {
        const json j = json::parse(raw.substr(14), nullptr, false);
        if (j.is_discarded() || !j.is_object()) return m;
        if (!j.contains("printer") || !j["printer"].is_string() || !WorkList::valid_target_id(j["printer"].get<std::string>())) return m;
        if (!j.contains("rev") || !j["rev"].is_number_integer() || j["rev"].get<long long>() < 0) return m;
        if (!j.contains("auto_start") || !j["auto_start"].is_boolean()) return m;
        json body = { { "rev", j["rev"] }, { "auto_start", j["auto_start"] } };
        if (j.contains("acknowledged")) {
            if (!j["acknowledged"].is_boolean()) return m;
            body["acknowledged"] = j["acknowledged"];
        }
        m.kind = Message::Kind::Rule;
        m.id   = j["printer"].get<std::string>();
        m.rev  = j["rev"].get<long long>();
        m.body = body;
        return m;
    }
    // PR 7: quiet hours.
    if (raw.compare(0, 18, "worklist_settings:") == 0) {
        const json j = json::parse(raw.substr(18), nullptr, false);
        if (j.is_discarded() || !j.is_object()) return m;
        if (!j.contains("rev") || !j["rev"].is_number_integer() || j["rev"].get<long long>() < 0) return m;
        json body = { { "rev", j["rev"] } };
        if (j.contains("quiet_hours")) {
            const json& q = j["quiet_hours"];
            if (q.is_null()) body["quiet_hours"] = nullptr;
            else {
                if (!q.is_object() || !q.contains("start_min") || !q.contains("end_min") || !q["start_min"].is_number_integer() ||
                    !q["end_min"].is_number_integer())
                    return m;
                const long long a = q["start_min"].get<long long>(), b = q["end_min"].get<long long>();
                if (a < 0 || a >= 1440 || b < 0 || b >= 1440 || a == b) return m;
                body["quiet_hours"] = { { "start_min", a }, { "end_min", b } };
            }
        }
        // PR 10: the hidden dispatcher switch (the page showed its warning first).
        if (j.contains("hidden_dispatcher")) {
            if (!j["hidden_dispatcher"].is_boolean()) return m;
            body["hidden_dispatcher"] = j["hidden_dispatcher"];
            if (j.contains("acknowledged")) {
                if (!j["acknowledged"].is_boolean()) return m;
                body["acknowledged"] = j["acknowledged"];
            }
        }
        if (body.size() == 1) return m;
        m.kind = Message::Kind::Settings;
        m.rev  = j["rev"].get<long long>();
        m.body = body;
        return m;
    }
    // A Snapmaker's own address: SnapmakerLan::add judges it (never the cloud, and the printer must answer).
    if (raw.compare(0, 21, "worklist_add_address:") == 0) {
        const json j = json::parse(raw.substr(21), nullptr, false);
        if (j.is_discarded() || !j.is_object() || !j.contains("address") || !j["address"].is_string()) return m;
        const std::string a = j["address"].get<std::string>();
        if (a.empty() || a.size() > 253) return m;
        for (char c : a)
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == ':' || c == '-' || c == '_')) return m;
        m.kind    = Message::Kind::AddAddress;
        m.address = a;
        return m;
    }
    if (raw.compare(0, 16, "worklist_export:") == 0) {
        const std::string id = raw.substr(16);
        if (!plain_id(id) || id.empty()) return m;
        m.kind = Message::Kind::Export;
        m.id   = id;
        return m;
    }
    const bool preview = raw.compare(0, 23, "worklist_start_preview:") == 0;
    if (preview || raw.compare(0, 15, "worklist_start:") == 0) {
        const json j = json::parse(raw.substr(preview ? 23 : 15), nullptr, false);
        if (j.is_discarded() || !j.is_object()) return m;
        if (!j.contains("id") || !j["id"].is_string() || j["id"].get<std::string>().empty() || !plain_id(j["id"].get<std::string>())) return m;
        std::string printer;
        if (j.contains("printer")) {
            if (!j["printer"].is_string()) return m;
            printer = j["printer"].get<std::string>();
            if (!printer.empty() && !WorkList::valid_target_id(printer)) return m;
        }
        // A wire the send takes: digits, ':', '-' and ',' only.
        auto wire_ok = [](const json& v) {
            if (!v.is_string() || v.get<std::string>().size() > 2000) return false;
            for (char c : v.get<std::string>())
                if (!((c >= '0' && c <= '9') || c == ':' || c == '-' || c == ',')) return false;
            return true;
        };
        if (preview) {
            m.kind    = Message::Kind::StartPreview;
            m.id      = j["id"].get<std::string>();
            m.printer = printer;
            if (j.contains("mapping")) {
                if (!wire_ok(j["mapping"]) || j["mapping"].get<std::string>().empty()) return Message();
                m.body = json{ { "mapping", j["mapping"] } };
            }
            return m;
        }
        if (!j.contains("rev") || !j["rev"].is_number_integer() || j["rev"].get<long long>() < 0) return m;
        // The tick is the person's: it must be there and true. The page never sends a dry run or a force.
        if (!j.contains("plate_clear") || !j["plate_clear"].is_boolean() || !j["plate_clear"].get<bool>()) return m;
        json body = { { "rev", j["rev"] }, { "confirm", true }, { "plate_clear", true } };
        if (!printer.empty()) body["printer"] = printer;
        for (const char* k : { "mapping", "ams_mapping" })
            if (j.contains(k)) {
                if (!wire_ok(j[k])) return m;
                body[k] = j[k];
            }
        // PR 12: the sheet said that this send goes through the Snapmaker cloud.
        if (j.contains("route") && j["route"] == "cloud") body["route"] = "cloud";
        // The warnings the sheet showed and the person ticked, by id.
        if (j.contains("accept_warnings")) {
            if (!WorkListDispatch::valid_warning_ids(j["accept_warnings"])) return m;
            body["accept_warnings"] = j["accept_warnings"];
        }
        m.kind    = Message::Kind::Start;
        m.id      = j["id"].get<std::string>();
        m.rev     = j["rev"].get<long long>();
        m.printer = printer;
        m.body    = body;
        return m;
    }
    return m;
}

// ---- file meta ---------------------------------------------------------------------------------------

static std::string trim(const std::string& s)
{
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char) s[b])) ++b;
    while (e > b && std::isspace((unsigned char) s[e - 1])) --e;
    return s.substr(b, e - b);
}

static std::vector<std::string> split(const std::string& s, const char* seps)
{
    std::vector<std::string> out;
    std::string              cur;
    for (char c : s) {
        if (std::strchr(seps, c) != nullptr) {
            out.push_back(trim(cur));
            cur.clear();
        } else {
            cur += c;
        }
    }
    out.push_back(trim(cur));
    return out;
}

long long parse_duration(const std::string& s)
{
    long long total = 0, num = 0;
    bool      have_num = false, any = false;
    for (char c : s) {
        if (c >= '0' && c <= '9') {
            num      = num * 10 + (c - '0');
            have_num = true;
            if (num > 100000000) return 0;
        } else if (have_num && (c == 'd' || c == 'h' || c == 'm' || c == 's')) {
            total += num * (c == 'd' ? 86400 : c == 'h' ? 3600 : c == 'm' ? 60 : 1);
            num      = 0;
            have_num = false;
            any      = true;
        } else if (c == ' ') {
            continue;
        } else {
            return 0;
        }
    }
    return have_num || !any ? 0 : total;
}

static bool wlp_ends_with_ci(const std::string& s, const char* suffix);

static std::vector<int> split_ints(const std::string& s)
{
    std::vector<int> out;
    for (const std::string& p : split(s, ",;")) out.push_back(std::atoi(p.c_str()));
    return out;
}

double sliced_nozzle(const FileMeta& meta, int tool)
{
    if (tool < 0 || meta.nozzles.empty()) return 0.;
    const size_t filaments = std::max(meta.filament_types.size(), size_t(tool) + 1);
    const size_t nozzle    = physical_extruder_for_filament(meta.nozzles.size(), filaments, meta.filament_map, unsigned(tool) + 1,
                                                            meta.nozzle_assignment);
    return nozzle < meta.nozzles.size() ? meta.nozzles[nozzle] : 0.;
}

std::string sliced_flow(const FileMeta& meta, int tool)
{
    if (tool < 0 || meta.filament_flows.empty()) return std::string();
    // The slicer reads a filament past the end of the list as Standard (filament_volume_type_at).
    return tool < (int) meta.filament_flows.size() ? meta.filament_flows[(size_t) tool] : std::string("standard");
}

void check_amounts(FileMeta& meta, const std::string& path)
{
    if (meta.filament_grams.empty() || wlp_ends_with_ci(path, ".3mf")) return;
    for (int t : used_tools(path))
        if (t >= (int) meta.filament_grams.size() || !(meta.filament_grams[(size_t) t] > 0)) {
            meta.filament_grams.clear();
            return;
        }
}

std::set<int> used_tools(const std::string& path)
{
    std::set<int>           out;
    boost::nowide::ifstream f(path, std::ios::binary);
    for (std::string line; std::getline(f, line);)
        if (line.size() > 1 && line[0] == 'T' && line[1] >= '0' && line[1] <= '9') out.insert(std::atoi(line.c_str() + 1));
    return out;
}

bool tool_can_be_mapped(const FileMeta& meta, int tool, int toolheads)
{
    return tool < toolheads || (meta.mapped_tools > 0 && !meta.nozzles.empty() && meta.mapped_tools <= meta.nozzles.size());
}

FileMeta read_gcode_meta(const std::string& text)
{
    FileMeta           m;
    std::istringstream in(text);
    std::string        line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] != ';') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = trim(line.substr(1, eq - 1));
        const std::string val = trim(line.substr(eq + 1));
        if (key == "printer_model" && m.printer_model.empty()) {
            m.printer_model = val.size() > 200 ? std::string() : val;
        } else if (key == "nozzle_diameter" && m.nozzles.empty()) {
            for (const std::string& p : split(val, ",;")) {
                char*        end = nullptr;
                const double d   = strtod_decimal_point(p.c_str(), &end); // whatever the UI language's decimal sign
                if (p.empty() || end == p.c_str() || !std::isfinite(d) || d <= 0 || d > 5) {
                    m.nozzles.clear();
                    break;
                }
                m.nozzles.push_back(d);
            }
        } else if (key == "filament_type" && m.filament_types.empty()) {
            m.filament_types = split(val, ";,");
        } else if (key == "filament_colour" && m.filament_colours.empty()) {
            m.filament_colours = split(val, ";,");
        } else if (key == "filament used [g]" && m.filament_grams.empty()) {
            for (const std::string& p : split(val, ",;")) {
                char*        end = nullptr;
                const double g   = strtod_decimal_point(p.c_str(), &end); // whatever the UI language's decimal sign
                if (p.empty() || end == p.c_str() || !std::isfinite(g) || g < 0 || g > 1e6) {
                    m.filament_grams.clear();
                    break;
                }
                m.filament_grams.push_back(g);
            }
        } else if (key == "filament_volume_type" && m.filament_flows.empty()) {
            m.filament_flows = split(val, ";,");
        } else if (key == "filament_nozzle_assignment" && m.nozzle_assignment.empty()) {
            m.nozzle_assignment = split_ints(val);
        } else if (key == "filament_map" && m.filament_map.empty()) {
            m.filament_map = split_ints(val);
        } else if (key == "physical_extruder_map" && m.mapped_tools == 0) {
            m.mapped_tools = split(val, ",;").size();
        } else if (key.compare(0, 23, "estimated printing time") == 0 && m.estimated_time_s == 0) {
            m.estimated_time_s = parse_duration(val);
        }
    }
    return m;
}

FileMeta read_3mf_meta(const std::string& project_settings, const std::string& slice_info)
{
    FileMeta   m;
    const json j = project_settings.empty() ? json() : json::parse(project_settings, nullptr, false);
    if (j.is_object()) {
        // Values are strings or arrays of strings in project_settings.config.
        auto strings = [&j](const char* key) {
            std::vector<std::string> out;
            if (!j.contains(key)) return out;
            const json& v = j[key];
            if (v.is_string()) out.push_back(v.get<std::string>());
            else if (v.is_array())
                for (const json& e : v) {
                    if (!e.is_string()) return std::vector<std::string>();
                    out.push_back(e.get<std::string>());
                }
            return out;
        };
        const std::vector<std::string> model = strings("printer_model");
        if (!model.empty() && model.front().size() <= 200) m.printer_model = trim(model.front());
        for (const std::string& p : strings("nozzle_diameter")) {
            char*        end = nullptr;
            const double d   = strtod_decimal_point(p.c_str(), &end);
            if (p.empty() || end == p.c_str() || !std::isfinite(d) || d <= 0 || d > 5) {
                m.nozzles.clear();
                break;
            }
            m.nozzles.push_back(d);
        }
        m.filament_types   = strings("filament_type");
        m.filament_colours = strings("filament_colour");
    }
    // <metadata key="prediction" value="1234"/> of the first plate.
    const size_t k = slice_info.find("key=\"prediction\"");
    if (k != std::string::npos) {
        const size_t v = slice_info.find("value=\"", k);
        if (v != std::string::npos && v - k < 64) {
            const size_t b = v + 7, e = slice_info.find('"', b);
            long long    secs = 0;
            if (e != std::string::npos && parse_rev(slice_info.substr(b, e - b), secs)) m.estimated_time_s = secs;
        }
    }
    // <filament id="1" type="PLA" color="#FFFFFF" used_m="..." used_g="3.2"/> of the first plate: the
    // filaments the print uses (id = project filament, from 1). Not listed = not used.
    const size_t plate_end = slice_info.find("</plate>");
    const std::string first = slice_info.substr(0, plate_end);
    auto attr = [](const std::string& tag, const char* name) {
        const std::string key = std::string(" ") + name + "=\"";
        const size_t      a   = tag.find(key);
        if (a == std::string::npos) return std::string();
        const size_t b = a + key.size(), e = tag.find('"', b);
        return e == std::string::npos ? std::string() : tag.substr(b, e - b);
    };
    std::vector<double> grams;
    bool                bad = false;
    for (size_t pos = first.find("<filament "); pos != std::string::npos; pos = first.find("<filament ", pos + 1)) {
        const size_t      end = first.find('>', pos);
        const std::string tag = first.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        char*             e1  = nullptr;
        const std::string ids = attr(tag, "id"), gs = attr(tag, "used_g");
        const long        id  = std::strtol(ids.c_str(), &e1, 10);
        char*             e2  = nullptr;
        const double      g   = strtod_decimal_point(gs.c_str(), &e2);
        if (ids.empty() || e1 == ids.c_str() || id < 1 || id > 256 || gs.empty() || e2 == gs.c_str() || !std::isfinite(g) || g < 0) {
            bad = true;
            break;
        }
        if (grams.size() < (size_t) id) grams.resize((size_t) id, 0.0);
        grams[(size_t) id - 1] = g;
    }
    if (!bad && !grams.empty()) {
        if (grams.size() < m.filament_types.size()) grams.resize(m.filament_types.size(), 0.0);
        m.filament_grams = grams;
    }
    return m;
}

static bool wlp_ends_with_ci(const std::string& s, const char* suffix)
{
    const size_t n = std::strlen(suffix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i)
        if (std::tolower((unsigned char) s[s.size() - n + i]) != suffix[i]) return false;
    return true;
}

static FileMeta wlp_read_gcode_3mf(const std::string& path)
{
    constexpr size_t MAX_SETTINGS = 8 * 1024 * 1024, HEAD = 256 * 1024;
    mz_zip_archive   zip;
    mz_zip_zero_struct(&zip);
    if (!open_zip_reader(&zip, path)) return FileMeta();
    auto extract = [&zip](const char* name, size_t max_bytes) {
        const int                index = mz_zip_reader_locate_file(&zip, name, nullptr, 0);
        mz_zip_archive_file_stat st;
        if (index < 0 || !mz_zip_reader_file_stat(&zip, mz_uint(index), &st) || st.m_uncomp_size > max_bytes) return std::string();
        std::string data(size_t(st.m_uncomp_size), '\0');
        if (!data.empty() && !mz_zip_reader_extract_to_mem(&zip, mz_uint(index), &data[0], data.size(), 0)) return std::string();
        return data;
    };
    FileMeta m = read_3mf_meta(extract("Metadata/project_settings.config", MAX_SETTINGS), extract("Metadata/slice_info.config", MAX_SETTINGS));
    if (m.printer_model.empty()) {
        // No project settings: the first plate's G-code head carries the same comment lines.
        const mz_uint count = mz_zip_reader_get_num_files(&zip);
        for (mz_uint i = 0; i < count; ++i) {
            mz_zip_archive_file_stat st;
            if (!mz_zip_reader_file_stat(&zip, i, &st)) continue;
            const std::string name = st.m_filename;
            if (name.compare(0, 15, "Metadata/plate_") != 0 || !wlp_ends_with_ci(name, ".gcode")) continue;
            mz_zip_reader_extract_iter_state* it = mz_zip_reader_extract_iter_new(&zip, i, 0);
            if (it == nullptr) break;
            std::string head(HEAD, '\0');
            head.resize(mz_zip_reader_extract_iter_read(it, &head[0], head.size()));
            mz_zip_reader_extract_iter_free(it);
            const FileMeta g = read_gcode_meta(head);
            m.printer_model  = g.printer_model;
            if (m.nozzles.empty()) m.nozzles = g.nozzles;
            if (m.filament_types.empty()) m.filament_types = g.filament_types;
            if (m.filament_colours.empty()) m.filament_colours = g.filament_colours;
            if (m.filament_grams.empty()) m.filament_grams = g.filament_grams;
            if (m.estimated_time_s == 0) m.estimated_time_s = g.estimated_time_s;
            break;
        }
    }
    close_zip_reader(&zip);
    return m;
}

json add_outcome(int added, size_t count, int skipped, const std::string& first_error, bool cancelled)
{
    json a = { { "action", "add" }, { "added", added }, { "count", count }, { "skipped", skipped }, { "cancelled", cancelled || count == 0 } };
    auto files = [](long long n) { return std::to_string(n) + (n == 1 ? " file" : " files"); };
    if (cancelled || count == 0) {
        a["ok"]      = true;
        a["message"] = "No files were added: the file picker was closed without a file.";
        return a;
    }
    a["ok"] = first_error.empty() && added > 0;
    if (a["ok"].get<bool>()) {
        a["message"] = files(added) + " added to the Work List.";
        return a;
    }
    const std::string why = first_error.empty() ? std::string("the hub took none of them.") : first_error;
    a["error"]            = why;
    a["message"]          = added > 0 ? files(added) + " added, " + files((long long) count - added) + " not added: " + why
                                      : "Nothing was added: " + why;
    return a;
}

FileMeta read_file_meta(const std::string& path)
{
    if (wlp_ends_with_ci(path, ".gcode.3mf")) return wlp_read_gcode_3mf(path);
    std::string lower = path;
    for (char& c : lower) c = (char) std::tolower((unsigned char) c);
    if (lower.size() < 6 || lower.compare(lower.size() - 6, 6, ".gcode") != 0) return FileMeta();
    boost::nowide::ifstream f(path, std::ios::binary);
    if (!f) return FileMeta();
    constexpr std::streamoff CHUNK = 256 * 1024;
    f.seekg(0, std::ios::end);
    const std::streamoff size = f.tellg();
    if (size <= 0) return FileMeta();
    std::string text;
    auto        read_at = [&](std::streamoff at, std::streamoff n) {
        std::string buf((size_t) n, '\0');
        f.clear();
        f.seekg(at);
        f.read(&buf[0], n);
        buf.resize((size_t) std::max<std::streamoff>(0, f.gcount()));
        return buf;
    };
    if (size <= 2 * CHUNK) {
        text = read_at(0, size);
    } else {
        text = read_at(0, CHUNK);
        std::string tail = read_at(size - CHUNK, CHUNK);
        const size_t nl  = tail.find('\n'); // drop the cut first line
        text += "\n" + (nl == std::string::npos ? std::string() : tail.substr(nl + 1));
    }
    return read_gcode_meta(text);
}

json page_rows(const json& rows, long long now)
{
    json out = json::array();
    if (!rows.is_array()) return out;
    for (const json& row : rows) {
        if (!row.is_object() || !row.contains("id") || !row["id"].is_string()) continue;
        const std::string id = row["id"].get<std::string>();
        if (!WorkList::valid_target_id(id)) continue;
        const WorkList::Printer p = WorkList::printer_from_row(row, now);
        // As Store::plate_clear: a row the hub marks stale is no fact.
        const bool stale = row.contains("stale") && !(row["stale"].is_boolean() && !row["stale"].get<bool>());
        auto       str   = [&](const char* k) {
            return row.contains(k) && row[k].is_string() ? row[k].get<std::string>() : std::string();
        };
        std::string name = str("alias");
        if (name.empty()) name = str("name");
        if (name.empty()) name = id;
        std::string model = str("model_key");
        if (model.empty()) model = str("model");
        std::string state = !p.online ? "offline" : stale || p.state.empty() ? "unknown" : p.state;
        out.push_back({ { "id", id }, { "name", name }, { "model", model }, { "kind", p.kind }, { "online", p.online }, { "state", state },
                        { "plate_offered", !stale && WorkList::can_confirm_plate(p) },
                        { "can_send", WorkList::capability(p).can_send }, { "can_auto", WorkList::auto_rollout(p) },
                        { "auto_why", WorkList::manual_only_reason(p) }, { "route", p.cloud_route ? "cloud" : "" } });
    }
    return out;
}

json add_body(const std::string& path, const FileMeta& meta, const std::string& printer_id, long long rev)
{
    json nozzles = json::array();
    for (double d : meta.nozzles) nozzles.push_back(d);
    json fil = json::array();
    for (size_t i = 0; i < meta.filament_types.size(); ++i)
    {
        fil.push_back({ { "index", (int) i }, { "type", meta.filament_types[i] },
                        { "colour", i < meta.filament_colours.size() ? meta.filament_colours[i] : std::string() } });
        // PR 6: the grams say which filaments the print uses (the checks skip the others).
        if (meta.filament_grams.size() >= meta.filament_types.size()) fil.back()["grams"] = meta.filament_grams[i];
        // A .gcode header lists its filaments by the G-code's tools, so filament i is tool i.
        if (!wlp_ends_with_ci(path, ".3mf")) {
            const double nozzle = sliced_nozzle(meta, (int) i);
            if (nozzle > 0) fil.back()["nozzle"] = nozzle;
            const std::string flow = sliced_flow(meta, (int) i);
            if (!flow.empty()) fil.back()["flow"] = flow;
        }
    }
    const size_t slash = path.find_last_of("/\\");
    std::string  title = slash == std::string::npos ? path : path.substr(slash + 1);
    json        job   = { { "title", title },
                          { "sliced_for", { { "printer_model", meta.printer_model }, { "nozzles", nozzles } } },
                          { "filaments", fil },
                          { "estimated_time_s", meta.estimated_time_s },
                          { "start", "manual" } };
    job["target"] = printer_id.empty() ? json{ { "model", meta.printer_model } } : json{ { "printer", printer_id } };
    return json{ { "rev", rev }, { "file", path }, { "job", job } };
}

} // namespace WorkListPage
} // namespace Slic3r
