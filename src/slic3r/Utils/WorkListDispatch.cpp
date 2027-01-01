#include "WorkListDispatch.hpp"

#include <random>

namespace Slic3r {
namespace WorkListDispatch {

using json = nlohmann::json;

static std::string wld_str(const json& j, const char* key)
{
    if (!j.is_object()) return std::string();
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::string new_ticket()
{
    static const char* hexd = "0123456789abcdef";
    std::random_device rd;
    std::string        t;
    while (t.size() < 32) {
        unsigned v = rd();
        for (int k = 0; k < 8 && t.size() < 32; ++k, v >>= 4) t += hexd[v & 15];
    }
    return t;
}

bool valid_ticket(const std::string& t)
{
    if (t.size() != 32) return false;
    for (char c : t)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

bool valid_warning_ids(const json& v)
{
    if (!v.is_array() || v.empty() || v.size() > 8) return false;
    for (const json& id : v) {
        if (!id.is_string()) return false;
        const std::string s = id.get<std::string>();
        if (s.empty() || s.size() > 200) return false;
        for (char c : s)
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || std::string("_.:=/,-").find(c) != std::string::npos)) return false;
    }
    return true;
}

std::vector<std::string> accepted_warnings(const json& overrides)
{
    std::vector<std::string> out;
    if (!overrides.is_object() || !overrides.contains("accept_warnings") || !valid_warning_ids(overrides["accept_warnings"])) return out;
    for (const json& id : overrides["accept_warnings"]) out.push_back(id.get<std::string>());
    return out;
}

std::string target_kind(const std::string& id)
{
    if (id.compare(0, 3, "sm:") == 0) return "snapmaker";
    if (id.compare(0, 3, "ph:") == 0) return "printhost";
    return "bambu";
}

// A stored option: true / false (or 1 / 0) -> 1 / 0; anything else -> -1 (the printer's default).
static int wld_tri(const json& options, const char* key)
{
    if (!options.is_object() || !options.contains(key)) return -1;
    const json& v = options[key];
    if (v.is_boolean()) return v.get<bool>() ? 1 : 0;
    if (v.is_number_integer()) return v.get<long long>() != 0 ? 1 : 0;
    return -1;
}

// A wire as the job stores it: {kind, wire}. Only wires made of digits, ':', '-' and ',' pass.
static std::string wld_wire(const json& v)
{
    std::string w;
    if (v.is_string()) w = v.get<std::string>();
    else if (v.is_object()) w = wld_str(v, "wire");
    for (char c : w)
        if (!((c >= '0' && c <= '9') || c == ':' || c == '-' || c == ',')) return std::string();
    return w.size() > 2000 ? std::string() : w;
}

SendPlan send_plan(const json& job, const std::string& printer, const json& overrides, bool dry_run)
{
    SendPlan p;
    p.printer = printer;
    p.dry_run = dry_run;
    if (job.is_object() && job.contains("payload") && job["payload"].is_object()) p.name = wld_str(job["payload"], "name");
    const json options = job.is_object() && job.contains("options") && job["options"].is_object() ? job["options"] : json::object();
    p.bed_leveling       = wld_tri(options, "bed_leveling");
    p.flow_cali          = wld_tri(options, "flow_cali");
    p.timelapse          = wld_tri(options, "timelapse");
    p.use_ams            = wld_tri(options, "use_ams");
    p.nozzle_offset_cali = wld_tri(options, "nozzle_offset_cali");
    const int unload     = wld_tri(options, "unload_at_end");
    if (unload >= 0) p.unload_at_end = unload ? "1" : "0";
    if (options.contains("extended") && options["extended"].is_object())
        for (auto it = options["extended"].begin(); it != options["extended"].end(); ++it)
            if (it.value().is_string() && it.key().size() < 64 && it.value().get<std::string>().size() < 1000)
                p.extended[it.key()] = it.value().get<std::string>();

    // The job's own fixed mapping, as its send dialog captured it.
    const json mapping = job.is_object() && job.contains("mapping") ? job["mapping"] : json("auto");
    if (mapping.is_object()) {
        const std::string kind = wld_str(mapping, "kind"), wire = wld_wire(mapping);
        if (kind == "ams") p.ams_mapping = wire;
        else if (kind == "slots") p.mapping = wire;
    }
    // The confirm sheet's choice wins (a key present but empty = automatic).
    if (overrides.is_object()) {
        if (overrides.contains("mapping")) p.mapping = wld_wire(overrides["mapping"]);
        if (overrides.contains("ams_mapping")) p.ams_mapping = wld_wire(overrides["ams_mapping"]);
    }
    // A Bambu printer takes the AMS form only; every other printer the positional one.
    if (target_kind(printer) == "bambu") p.mapping.clear();
    else p.ams_mapping.clear();
    return p;
}

json payload_sidecar(const json& job, const std::string& printer)
{
    json s;
    const json sliced = job.is_object() && job.contains("sliced_for") && job["sliced_for"].is_object() ? job["sliced_for"] : json::object();
    s["printer"]   = { { "id", printer }, { "kind", target_kind(printer) }, { "model", wld_str(sliced, "printer_model") } };
    s["mode"]      = "print";
    s["source"]    = "worklist";
    s["filaments"] = json::array();
    const json fil = job.is_object() && job.contains("filaments") && job["filaments"].is_array() ? job["filaments"] : json::array();
    // A sidecar lists the filaments the print uses (every one listed needs a toolhead). A job made from
    // a file lists all the file names; once it says how much of any it uses, the 0 g ones are left out.
    auto grams = [](const json& f) { return f.is_object() && f.contains("grams") && f["grams"].is_number() ? f["grams"].get<double>() : 0.0; };
    bool amounts = false;
    for (const json& f : fil) amounts |= grams(f) > 0;
    for (const json& f : fil)
        if (f.is_object() && f.contains("index") && f["index"].is_number_integer() && f["index"].get<long long>() >= 0 &&
            f["index"].get<long long>() < 64 && (!amounts || grams(f) > 0)) {
            s["filaments"].push_back({ { "index", f["index"] }, { "type", wld_str(f, "type") }, { "colour", wld_str(f, "colour") },
                                       { "grams", grams(f) } });
            // The G-code's tool, when the project moved the filament: the send maps the printer's
            // toolheads by it (SnapmakerLan::gcode_mapping).
            if (f.contains("tool") && f["tool"].is_number_integer() && f["tool"].get<long long>() >= 0 && f["tool"].get<long long>() < 64)
                s["filaments"].back()["tool"] = f["tool"];
        }
    if (job.is_object() && job.contains("payload") && job["payload"].is_object()) s["sent_name"] = wld_str(job["payload"], "name");
    const json mapping = job.is_object() && job.contains("mapping") ? job["mapping"] : json("auto");
    if (mapping.is_object() && wld_str(mapping, "kind") == "slots" && !wld_wire(mapping).empty()) s["mapping"] = wld_wire(mapping);
    const json options = job.is_object() && job.contains("options") && job["options"].is_object() ? job["options"] : json::object();
    if (wld_tri(options, "unload_at_end") >= 0) s["unload_at_end"] = wld_tri(options, "unload_at_end") == 1;
    if (!sliced.empty() && sliced.contains("nozzles")) s["nozzle_diameters"] = sliced["nozzles"];
    return s;
}

std::string outcome_word(bool ok, bool dry_run, bool transfer_started)
{
    if (dry_run) return "dry_run";
    if (ok) return "sent";
    return transfer_started ? "lost" : "failed";
}

bool send_in_doubt(const json& result, const std::string& kind, int max_pct)
{
    auto yes = [&](const char* key) { return result.is_object() && result.contains(key) && result[key].is_boolean() && result[key].get<bool>(); };
    if (yes("uploaded") || yes("reused_file") || yes("start_in_doubt")) return true;
    return kind == "bambu" && max_pct > 5;
}

} // namespace WorkListDispatch
} // namespace Slic3r
