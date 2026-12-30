#include "WorkListAdd.hpp"

#include "WorkList.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace Slic3r {
namespace WorkListAdd {

using json = nlohmann::json;

static std::string trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && std::isspace((unsigned char) s[a])) ++a;
    while (b > a && std::isspace((unsigned char) s[b - 1])) --b;
    return s.substr(a, b - a);
}

static bool iends_with(const std::string& s, const std::string& suffix)
{
    if (s.size() < suffix.size()) return false;
    for (size_t i = 0; i < suffix.size(); ++i)
        if (std::tolower((unsigned char) s[s.size() - suffix.size() + i]) != std::tolower((unsigned char) suffix[i])) return false;
    return true;
}

json mapping_json(const std::string& kind, const std::string& wire)
{
    const std::string w = trim(wire);
    if (w.empty()) return "auto";
    return json{ { "kind", kind.empty() ? std::string("slots") : kind }, { "wire", w } };
}

std::string payload_name(const std::string& wanted, int plate_index, bool gcode_3mf)
{
    // Only the last path element: a dialog's name may carry a folder ("prints/benchy.gcode").
    std::string name = wanted;
    const size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    std::string clean;
    for (unsigned char c : name) {
        if (c < 0x20 || c == 0x7f) continue;
        if (std::string("<>:\"|?*").find((char) c) != std::string::npos) continue;
        clean += (char) c;
    }
    clean = trim(clean);
    // Whatever extension it came with, the format decides the one it leaves with.
    for (const char* ext : { ".gcode.3mf", ".3mf", ".gcode" })
        if (iends_with(clean, ext)) {
            clean.resize(clean.size() - std::string(ext).size());
            break;
        }
    while (!clean.empty() && (clean.back() == '.' || clean.back() == ' ')) clean.pop_back();
    if (clean.size() > 120) clean.resize(120);
    if (clean.empty() || clean == "." || clean == "..") clean = "plate_" + std::to_string(plate_index < 0 ? 1 : plate_index + 1);
    return clean + (gcode_3mf ? ".gcode.3mf" : ".gcode");
}

Plan plan(const PlateJob& plate, const Choice& choice)
{
    Plan        p;
    const std::string model = trim(plate.printer_model);
    const bool  to_printer  = WorkList::valid_target_id(choice.printer_id);
    if (!to_printer && model.empty()) {
        p.status = 400;
        p.error  = "The printer model this plate was sliced for is not known, so it can only go to one saved printer.";
        return p;
    }
    p.to_pool = !to_printer;
    if (p.to_pool && (choice.printer_id == "host" || choice.printer_id == "connect"))
        p.note = "This printer is not saved as a device, so the job waits under \"Any " + model + "\".";

    json nozzles = json::array();
    for (double d : plate.nozzles)
        if (std::isfinite(d) && d > 0) nozzles.push_back(d);
    json fil = json::array();
    for (const Filament& f : plate.filaments) {
        fil.push_back({ { "index", f.index }, { "type", f.type }, { "colour", f.colour }, { "grams", std::isfinite(f.grams) ? f.grams : 0.0 } });
        if (f.tool >= 0) fil.back()["tool"] = f.tool;
        if (std::isfinite(f.nozzle) && f.nozzle > 0) fil.back()["nozzle"] = f.nozzle;
        if (!f.flow.empty()) fil.back()["flow"] = f.flow;
    }

    std::string title = trim(plate.plate_name);
    if (title.empty()) title = trim(plate.project_title);
    if (title.empty()) title = "Plate " + std::to_string(plate.plate_index < 0 ? 1 : plate.plate_index + 1);

    json job = { { "title", title },
                 { "plate_number", plate.plate_index < 0 ? 0 : plate.plate_index + 1 },
                 { "plate_name", plate.plate_name },
                 { "project_title", plate.project_title },
                 { "sliced_for", { { "printer_model", model }, { "nozzles", nozzles }, { "bed_type", plate.bed_type } } },
                 { "filaments", fil },
                 { "estimated_time_s", plate.estimated_time_s > 0 ? plate.estimated_time_s : 0 },
                 { "options", choice.options.is_object() ? choice.options : json::object() },
                 { "mapping", mapping_json(choice.mapping_kind, choice.mapping_wire) },
                 { "start", "manual" },
                 { "input_hash", plate.input_hash } };
    job["target"] = to_printer ? json{ { "printer", choice.printer_id } } : json{ { "model", model } };
    p.job         = std::move(job);
    return p;
}

json body(const Plan& plan, const std::string& payload_path, const std::string& thumbnail_path, long long rev)
{
    json b = { { "rev", rev }, { "file", payload_path }, { "job", plan.job } };
    if (!thumbnail_path.empty()) b["thumbnail"] = thumbnail_path;
    return b;
}

static json parse(const std::string& s)
{
    const json j = json::parse(s, nullptr, false);
    return j.is_discarded() ? json() : j;
}

long long read_rev(const Call& call)
{
    std::pair<int, std::string> res { 503, "" };
    try { res = call("GET", "", ""); } catch (...) {}
    const json j = res.first == 200 ? parse(res.second) : json();
    return j.is_object() && j.contains("rev") && j["rev"].is_number_integer() ? j["rev"].get<long long>() : -1;
}

std::string pool_problem(const Call& call, const std::string& job_id)
{
    if (job_id.empty()) return std::string();
    std::pair<int, std::string> res { 503, "" };
    try { res = call("GET", "", ""); } catch (...) {}
    const json j = res.first == 200 ? parse(res.second) : json();
    if (!j.is_object() || !j.contains("jobs") || !j["jobs"].is_array()) return std::string();
    for (const json& row : j["jobs"]) {
        if (!row.is_object() || !row.contains("id") || row["id"] != job_id || !row.contains("compat") || !row["compat"].is_object()) continue;
        const json& c = row["compat"];
        if (c.contains("state") && c["state"] == "none" && c.contains("text") && c["text"].is_string()) return c["text"].get<std::string>();
    }
    return std::string();
}

std::pair<int, std::string> post_job(const Call& call, const std::function<json(long long)>& make_body, long long& rev)
{
    if (rev < 0) rev = read_rev(call);
    std::pair<int, std::string> res { 503, json{ { "error", "The phone hub did not answer." }, { "code", "no_hub" } }.dump() };
    if (rev < 0) return res;
    for (int attempt = 0; attempt < 2; ++attempt) {
        try { res = call("POST", "/jobs", make_body(rev).dump()); } catch (...) { res = { 502, std::string() }; }
        const json b = parse(res.second);
        if (attempt == 0 && res.first == 409 && b.is_object() && b.contains("code") && b["code"].is_string() && b["code"].get<std::string>() == "stale") {
            rev = read_rev(call); // somebody else changed the list: once more on the new rev
            if (rev < 0) break;
            continue;
        }
        if (res.first == 200 && b.is_object() && b.contains("rev") && b["rev"].is_number_integer()) rev = b["rev"].get<long long>();
        break;
    }
    return res;
}

bool printer_refused(int status, const std::string& reply_body)
{
    if (status < 400) return false;
    const json        j    = parse(reply_body);
    const std::string code = j.is_object() && j.contains("code") && j["code"].is_string() ? j["code"].get<std::string>() : std::string();
    return code == "unknown_printer" || code == "not_a_target" || code == "model_mismatch";
}

std::string all_plates_sentence(int added, size_t count, const std::string& where, const std::string& first_error)
{
    if (added <= 0) return first_error.empty() ? std::string("Not added to the Work List.") : first_error;
    std::string s = std::to_string(added);
    if ((size_t) added < count) s += " of " + std::to_string(count);
    s += count == 1 ? " sliced plate" : " sliced plates";
    s += " added to the Work List" + (where.empty() ? std::string() : " (" + where + ")") + ".";
    if (!first_error.empty()) {
        // The rest was not: only the reason, the sentence above already says what happened.
        static const std::string lead = "Not added to the Work List: ";
        std::string              why  = first_error.compare(0, lead.size(), lead) == 0 ? first_error.substr(lead.size()) : first_error;
        if (!why.empty()) why[0] = (char) std::toupper((unsigned char) why[0]);
        s += " " + why;
    }
    return s;
}

std::string toolheads_wire(const std::map<int, int>& chosen, const std::vector<int>& used_filaments, int toolheads)
{
    std::string wire;
    for (int f : used_filaments) {
        const auto it = chosen.find(f);
        if (f < 0 || it == chosen.end() || it->second < 0 || it->second >= toolheads) continue;
        if (!wire.empty()) wire += ",";
        wire += std::to_string(f) + ":" + std::to_string(it->second);
    }
    return wire;
}

std::string where_text(const Plan& plan, const std::string& printer_name)
{
    if (plan.to_pool || !plan.job.is_object() || !plan.job.contains("target")) {
        const std::string m = plan.job.is_object() && plan.job.contains("target") ? plan.job["target"].value("model", std::string()) : std::string();
        return "Any " + m;
    }
    const std::string id = plan.job["target"].value("printer", std::string());
    return printer_name.empty() ? id : printer_name;
}

std::string outcome_sentence(int status, const std::string& reply_body, const std::string& where)
{
    if (status == 200) return where.empty() ? "Added to the Work List." : "Added to the Work List (" + where + ").";
    const json j = parse(reply_body);
    if (j.is_object() && j.contains("error") && j["error"].is_string() && !j["error"].get<std::string>().empty())
        return "Not added to the Work List: " + j["error"].get<std::string>();
    if (status == 0 || status == 502 || status == 503) return "Not added to the Work List: the phone hub did not answer.";
    return "Not added to the Work List: the hub refused (" + std::to_string(status) + ").";
}

} // namespace WorkListAdd
} // namespace Slic3r
