#ifndef slic3r_CrealityPrintModel_hpp_
#define slic3r_CrealityPrintModel_hpp_

#include <algorithm>
#include "libslic3r/AsciiCtype.hpp"
#include "libslic3r/LocalesUtils.hpp"
#include <cctype>
#include <cmath>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "Http.hpp"

// Network-free Creality K-series helpers, so Catch2 can pin the /info model table and the
// WebSocket host parse without a printer. Port of upstream Orca #14089's is_k1_family() /
// cfs_capable_models() / Http::get_host_from_url usage; this fork's Http::url_host is the
// equivalent (scheme and port stripped).

namespace Slic3r {
namespace CrealityPrintModel {

// K1-family firmware stores gcodes under /usr/data and uses a stricter WebSocket
// protocol (TEXT frames, heartbeat acks). Verified K1-family /info "model" values.
inline bool is_k1_family(const std::string &model)
{
    static const std::unordered_set<std::string> k1_models = {
        "K1",
        "K1 SE",
        "K1C",
        "K1_CFS-C",
    };
    return k1_models.count(model) > 0;
}

// CFS-capable models. One table for capability checks and display names.
// K2-platform /info values are F-codes; K1-family values are the literal names.
inline const std::map<std::string, std::string> &cfs_capable_models()
{
    static const std::map<std::string, std::string> models = {
        {"F008", "K2 Plus"},
        {"F012", "K2 Pro"},
        {"F021", "K2"},
        {"F022", "SPARKX i7"},
        {"F039", "K3"},
        {"K1", "K1"},
        {"K1 SE", "K1 SE"},
        {"K1C", "K1C"},
        {"K1_CFS-C", "K1_CFS-C"},
    };
    return models;
}

inline bool model_supports_multi_color(const std::string &model) { return cfs_capable_models().count(model) > 0; }

// K3 names used by is_k3(). The /info code F039 is also in cfs_capable_models():
// a K3 takes a CFS Nano (MF049) or a CFS on a Hub.
inline const std::map<std::string, std::string> &k3_models()
{
    static const std::map<std::string, std::string> models = {
        {"F039", "K3"},
    };
    return models;
}

inline bool is_k3(const std::string &model)
{
    if (k3_models().count(model) > 0)
        return true;
    const std::string prefix = "Creality ";
    std::string       n      = model;
    if (n.size() > prefix.size() && n.compare(0, prefix.size(), prefix) == 0)
        n = n.substr(prefix.size());
    if (k3_models().count(n) > 0)
        return true;
    for (const auto &kv : k3_models())
        if (kv.second == n || kv.second == model)
            return true;
    return false;
}

inline std::string model_display_name(const std::string &model)
{
    auto &      names = cfs_capable_models();
    const auto  it    = names.find(model);
    return it != names.end() ? it->second : std::string{};
}

// Preset printer_model values are "Creality K1C", while /info uses "K1C".
inline std::string strip_vendor_prefix(const std::string &model)
{
    const std::string prefix = "Creality ";
    if (model.size() > prefix.size() && model.compare(0, prefix.size(), prefix) == 0)
        return model.substr(prefix.size());
    return model;
}

inline bool is_known_model(const std::string &model)
{
    return is_k1_family(model) || model_supports_multi_color(model) || k3_models().count(model) > 0;
}

// Send-dialog probe: K1/K2 CFS boxes, and the K3's CFS Nano / Hub plus its four nozzles.
inline bool model_reports_filaments(const std::string &model)
{
    return model_supports_multi_color(model) || is_k1_family(model) || is_k3(model);
}

// /info codes and preset names ("Creality K1", "K1 Max", "K1C_CFS-C").
inline bool looks_like_k1_family(const std::string &model)
{
    if (is_k1_family(model))
        return true;
    const std::string n = strip_vendor_prefix(model);
    if (is_k1_family(n))
        return true;
    return n.size() >= 2 && n[0] == 'K' && n[1] == '1';
}

// Prefer a known /info model. An empty or unknown /info value falls back to the
// preset's printer_model so a K1 never regresses to the K2 /mnt/UDISK root.
inline std::string resolve_model(const std::string &info_model, const std::string &preset_model)
{
    if (is_known_model(info_model))
        return info_model;
    const std::string n = strip_vendor_prefix(preset_model);
    if (is_known_model(n))
        return n;
    for (const auto &kv : cfs_capable_models())
        if (kv.second == n || kv.second == preset_model)
            return kv.first;
    for (const auto &kv : k3_models())
        if (kv.second == n || kv.second == preset_model)
            return kv.first;
    if (!n.empty())
        return n;
    return info_model;
}

// A printer preset whose machine may carry a CFS / CFS-C, so the Filaments row can offer "Sync
// filaments from CFS". The preset's printer_model is "Creality <model>": the K1 family (K1, K1C,
// K1 SE, K1 Max and their _CFS-C variants), the K2 family (K2, K2 Plus, K2 Pro...) and SPARKX.
// Matched on the model's first word after the vendor prefix, never a bare "K2" prefix of any
// string: "K20", "K2X" or another vendor's "K2 ..." do not match. A bare /info code (F008, K1C)
// counts only when the capability table knows it. The probe itself still decides whether a CFS
// is attached; this only decides whether the button is shown.
inline bool preset_model_may_have_cfs(const std::string &printer_model)
{
    const std::string prefix = "Creality ";
    if (printer_model.compare(0, prefix.size(), prefix) != 0)
        return model_supports_multi_color(printer_model) || is_k3(printer_model);
    const std::string n = strip_vendor_prefix(printer_model);
    if (n.empty() || n == printer_model)
        return false;
    if (model_supports_multi_color(resolve_model("", printer_model)))
        return true;
    // First word, without a "_CFS-C" style suffix: "K1C_CFS-C" -> "K1C", "K2 Plus" -> "K2".
    std::string family = n.substr(0, n.find(' '));
    family             = family.substr(0, family.find('_'));
    static const std::unordered_set<std::string> families = {"K1", "K1C", "K1SE", "K2", "K3", "SPARKX"};
    return families.count(family) > 0;
}

// K1-family: /usr/data. Everything else (K2 / K2 Pro / K2 Plus / SPARKX i7, and an
// unknown model with no K1-like preset fallback) uses /mnt/UDISK.
inline std::string gcode_root(const std::string &model) { return looks_like_k1_family(model) ? "/usr/data" : "/mnt/UDISK"; }

inline std::string gcode_root_for(const std::string &info_model, const std::string &preset_model)
{
    return gcode_root(resolve_model(info_model, preset_model));
}

// Not for the K3: its folder differs between units and firmwares and only the printer's own file
// list names it (k3_wait_for_upload). Empty there, so no caller can start a K3 on a guessed path.
inline std::string gcode_path(const std::string &model, const std::string &filename)
{
    if (is_k3(model))
        return {};
    return gcode_root(model) + "/printer_data/gcodes/" + filename;
}

// A K3's file list names every file on the printer, so it can be far longer than any other message.
constexpr size_t K3_FILE_LIST_MAX_BYTES = 16 * 1024 * 1024;

// The object that carries the reply fields of a port-9999 message: the message itself, or its "result".
inline const nlohmann::json *file_list_root(const nlohmann::json &resp)
{
    if (!resp.is_object())
        return nullptr;
    if (resp.contains("result") && resp["result"].is_object())
        return &resp["result"];
    return &resp;
}

// Which of the two file-list replies a message carries. Read from the parsed keys: the older name is
// the beginning of the newer one, and of a third one CrealityPrint fills in itself.
struct FileListForms
{
    bool newer = false; // retGcodeFileInfo2: [ { name, path, ... } ]
    bool older = false; // retGcodeFileInfo: { fileInfo: "<folder>:<name>:<size>:...;<folder>:<name>:...;" }
};

inline nlohmann::json parse_file_list(const std::string &response)
{
    if (response.empty() || response.size() > K3_FILE_LIST_MAX_BYTES)
        return nlohmann::json();
    nlohmann::json resp = nlohmann::json::parse(response, nullptr, false);
    return resp.is_discarded() ? nlohmann::json() : resp;
}

inline FileListForms file_list_forms(const std::string &response)
{
    FileListForms         out;
    const nlohmann::json  resp = parse_file_list(response);
    const nlohmann::json *root = file_list_root(resp);
    if (root == nullptr)
        return out;
    out.newer = root->contains("retGcodeFileInfo2") && (*root)["retGcodeFileInfo2"].is_array();
    out.older = root->contains("retGcodeFileInfo") && (*root)["retGcodeFileInfo"].is_object();
    return out;
}

// The folder CrealityPrint 8 starts from. Newer reply: the first file's path, cut after "gcodes".
// Older reply: the text before the first ':' as it is (that text already is the folder). The newer
// reply wins when a message has both. Empty when the printer listed no usable path. `form` gets the
// name of the reply the folder came from.
inline std::string gcode_dir_from_file_list(const std::string &response, std::string *form = nullptr)
{
    const nlohmann::json  resp = parse_file_list(response);
    const nlohmann::json *root = file_list_root(resp);
    if (root == nullptr)
        return {};
    auto str_field = [](const nlohmann::json &j, const char *key) -> std::string {
        if (!j.is_object() || !j.contains(key) || !j[key].is_string())
            return {};
        return j[key].get<std::string>();
    };
    if (root->contains("retGcodeFileInfo2")) {
        const nlohmann::json &files = (*root)["retGcodeFileInfo2"];
        std::string           path  = files.is_array() && !files.empty() ? str_field(files[0], "path") : std::string();
        std::replace(path.begin(), path.end(), '\\', '/');
        std::string dir;
        const auto  pos = path.find("gcodes/");
        if (pos != std::string::npos) {
            dir = path.substr(0, pos + 6); // keep ".../gcodes"
        } else {
            const auto slash = path.find_last_of('/');
            if (slash != std::string::npos && slash > 0)
                dir = path.substr(0, slash);
        }
        if (!dir.empty()) {
            if (form)
                *form = "retGcodeFileInfo2";
            return dir;
        }
    }
    if (root->contains("retGcodeFileInfo")) {
        const std::string info = str_field((*root)["retGcodeFileInfo"], "fileInfo");
        std::string       dir  = info.substr(0, info.find(':'));
        while (!dir.empty() && dir.back() == '/')
            dir.pop_back();
        if (!dir.empty() && dir.front() == '/') {
            if (form)
                *form = "retGcodeFileInfo";
            return dir;
        }
    }
    return {};
}

// Whether the list names `filename`, in either reply form. Every entry is looked at, not only the first.
inline bool file_list_contains(const std::string &response, const std::string &filename)
{
    if (filename.empty())
        return false;
    const nlohmann::json  resp = parse_file_list(response);
    const nlohmann::json *root = file_list_root(resp);
    if (root == nullptr)
        return false;
    if (root->contains("retGcodeFileInfo2") && (*root)["retGcodeFileInfo2"].is_array()) {
        for (const nlohmann::json &f : (*root)["retGcodeFileInfo2"])
            if (f.is_object() && f.contains("name") && f["name"].is_string() && f["name"].get<std::string>() == filename)
                return true;
    }
    if (root->contains("retGcodeFileInfo") && (*root)["retGcodeFileInfo"].is_object()) {
        const nlohmann::json &older = (*root)["retGcodeFileInfo"];
        const std::string info = older.contains("fileInfo") && older["fileInfo"].is_string() ? older["fileInfo"].get<std::string>() : std::string();
        // "<folder>:<name>:<size>:...;" per file.
        size_t start = 0;
        while (start < info.size()) {
            size_t end = info.find(';', start);
            if (end == std::string::npos)
                end = info.size();
            const std::string entry  = info.substr(start, end - start);
            const size_t      first  = entry.find(':');
            if (first != std::string::npos) {
                const size_t second = entry.find(':', first + 1);
                const size_t len    = second == std::string::npos ? std::string::npos : second - first - 1;
                if (entry.substr(first + 1, len) == filename)
                    return true;
            }
            start = end + 1;
        }
    }
    return false;
}

inline std::string gcode_path_in_dir(const std::string &dir, const std::string &filename)
{
    if (dir.empty() || filename.empty())
        return {};
    if (dir.back() == '/')
        return dir + filename;
    return dir + "/" + filename;
}

// What one question about the K3's files brought back: the raw message for each reply form, "" = none.
struct K3FileListReply
{
    std::string newer; // carries retGcodeFileInfo2
    std::string older; // carries retGcodeFileInfo
};

// How long a K3 start may take after the upload. CrealityPrint asks every 2 s, about 10 times, then
// waits 1.5 s; the total here stays under 20 s, and a printer that never answers is given up on sooner.
struct K3WaitTimes
{
    int poll_ms     = 2000;  // from the start of one question to the start of the next
    int query_ms    = 8000;  // one question: connect, ask, read (a long file list takes a while to arrive)
    int form_ms     = 1000;  // after the older reply, how long to wait for the newer one
    int silent_ms   = 12000; // no file list at all by then: give up
    int total_ms    = 18000; // all questions together
    int after_ms    = 1500;  // between the last question and the start
    int max_polls   = 10;
};

struct K3UploadedFile
{
    std::string dir;                // "" = the printer did not say
    std::string form;               // the reply `dir` came from
    bool        answered  = false;  // it sent a file list at all
    bool        listed    = false;  // and the uploaded file was in it
    bool        cancelled = false;
    int         polls     = 0;
};

// Asks the printer for its file list until the uploaded file is in it, and learns the folder on the way.
// When the time runs out with a folder known the caller starts anyway, as CrealityPrint does.
// `query(ms)` asks once within ms; `pause(ms)` waits and returns false when the job was cancelled;
// `elapsed_ms()` counts from the end of the upload.
inline K3UploadedFile k3_wait_for_upload(const std::string &filename, const K3WaitTimes &times,
                                         const std::function<K3FileListReply(int)> &query,
                                         const std::function<bool(int)> &pause,
                                         const std::function<int()> &elapsed_ms)
{
    K3UploadedFile out;
    while (out.polls < times.max_polls) {
        const int begun = elapsed_ms();
        if (begun >= times.total_ms)
            break;
        const K3FileListReply reply = query(std::min(times.query_ms, times.total_ms - begun));
        ++out.polls;
        for (const std::string *body : {&reply.newer, &reply.older}) {
            if (body->empty())
                continue;
            out.answered = true;
            std::string       form;
            const std::string dir = gcode_dir_from_file_list(*body, &form);
            // The newer form replaces a folder learned from the older one, never the other way round.
            if (!dir.empty() && (out.dir.empty() || form == "retGcodeFileInfo2")) {
                out.dir  = dir;
                out.form = form;
            }
            if (file_list_contains(*body, filename))
                out.listed = true;
        }
        if (out.listed && !out.dir.empty())
            break;
        const int now = elapsed_ms();
        if (!out.answered && now >= times.silent_ms)
            break;
        if (!pause(std::max(0, std::min(begun + times.poll_ms, times.total_ms) - now))) {
            out.cancelled = true;
            return out;
        }
    }
    if (!out.dir.empty() && !pause(times.after_ms))
        out.cancelled = true;
    return out;
}

// A printer's answer for the log: its field names and any numeric code or error, never the values of
// the rest (a status message carries the printer's name, address and files).
inline std::string reply_summary(const std::string &reply)
{
    if (reply.empty())
        return "none";
    const nlohmann::json resp = nlohmann::json::parse(reply, nullptr, false);
    if (resp.is_discarded() || !resp.is_object())
        return "not JSON, " + std::to_string(reply.size()) + " bytes";
    std::string out;
    int         n = 0;
    for (auto it = resp.begin(); it != resp.end(); ++it) {
        if (++n > 12) {
            out += " ...";
            break;
        }
        if (!out.empty())
            out += " ";
        out += it.key().substr(0, 32);
        const bool code = it.key() == "code" || it.key() == "err" || it.key() == "error" || it.key() == "errcode" || it.key() == "result";
        if (code && it.value().is_number_integer())
            out += "=" + it.value().dump();
    }
    return out.empty() ? std::string("{}") : out;
}

// Upstream omits the multipart "path" field on CFS-capable models (CrealityPrint.cpp:158).
// K3 upload is the same /upload/<file> path CrealityPrint uses.
inline bool omit_upload_path(const std::string &model) { return model_supports_multi_color(model) || is_k3(model); }

// Strip scheme and port so the port-9999 WebSocket can resolve the host. This fork's
// Http::url_host is the equivalent of upstream Http::get_host_from_url for that job.
inline std::string ws_host(const std::string &print_host) { return Http::url_host(print_host); }

// The /info JSON's "model" field. Hostile or non-object bodies return "" and never throw.
inline std::string parse_model_from_info(const std::string &body)
{
    try {
        const nlohmann::json info = nlohmann::json::parse(body);
        if (info.is_object() && info.contains("model") && info["model"].is_string())
            return info["model"].get<std::string>();
    } catch (...) {}
    return {};
}

// CFS hardware variants Creality Print's device manager knows. The boxsInfo JSON may name
// them as a model code (MF003, ...) or a display string; unknown codes stay "CFS".
inline std::string cfs_variant_name(const std::string &code)
{
    static const std::map<std::string, std::string> variants = {
        {"MF003", "CFS"},
        {"CFS", "CFS"},
        {"MF050", "CFS-C"},
        {"CFS-C", "CFS-C"},
        {"MF040", "CFS Lite"},
        {"CFS Lite", "CFS Lite"},
        {"MF046", "CFS Mini"},
        {"CFS Mini", "CFS Mini"},
        {"MF049", "CFS Nano"},
        {"CFS Nano", "CFS Nano"},
        {"MF042", "CFS Pro"},
        {"CFS Pro", "CFS Pro"},
        {"CFS Nano2", "CFS Nano2"},
        {"MF051", "CFS Nano2"},
    };
    const auto it = variants.find(code);
    return it != variants.end() ? it->second : (code.empty() ? std::string("CFS") : code);
}

inline std::string normalize_filament_type(const std::string &filament_type)
{
    // Upstream CrealityPrintAgent: PCTG is treated as PC, PLA-CF as PLA.
    if (filament_type.rfind("PCTG", 0) == 0)
        return "PC";
    if (filament_type.rfind("PLA-CF", 0) == 0 || filament_type.rfind("PLA_CF", 0) == 0)
        return "PLA";
    static const std::vector<std::string> bases = {"PETG", "PET", "PLA", "ABS", "ASA", "TPU", "PC", "PA", "PVA", "HIPS"};
    for (const auto &base : bases) {
        if (filament_type.rfind(base, 0) == 0)
            return base;
    }
    return filament_type;
}

// Score visible compatible filament presets against CFS spool metadata (upstream
// CrealityPrintAgent::match_filament_preset). match_filament_preset_ref() returns the winning preset or nullptr,
// match_filament_preset() its filament_id, or empty.
struct FilamentPresetRef
{
    std::string name;
    std::string filament_id;
    std::string type;
    std::string vendor_name;
    bool        is_system     = true;
    bool        is_visible    = true;
    bool        is_compatible = true;
};

inline std::vector<std::string> name_words(const std::string &name)
{
    std::vector<std::string> words;
    std::string              word;
    const std::string        stem = name.substr(0, name.find('@'));
    for (char c : stem) {
        if (Slic3r::is_ascii_alnum(static_cast<unsigned char>(c)))
            word += static_cast<char>(Slic3r::ascii_tolower(static_cast<unsigned char>(c)));
        else if (!word.empty()) {
            words.push_back(word);
            word.clear();
        }
    }
    if (!word.empty())
        words.push_back(word);
    return words;
}

inline const FilamentPresetRef *match_filament_preset_ref(const std::vector<FilamentPresetRef> &presets,
                                                          const std::string &                   vendor,
                                                          const std::string &                   brand_name,
                                                          const std::string &                   base_type)
{
    auto to_lower = [](std::string s) {
        for (char &c : s)
            c = static_cast<char>(Slic3r::ascii_tolower(static_cast<unsigned char>(c)));
        return s;
    };
    const std::string vendor_lower = to_lower(vendor);
    const std::string brand_lower  = to_lower(brand_name);
    const std::string type_lower   = to_lower(base_type);

    std::unordered_set<std::string> spool_words{"generic"};
    for (const std::string &src : {brand_lower, vendor_lower, type_lower})
        for (auto &w : name_words(src))
            spool_words.insert(std::move(w));

    struct Match
    {
        const FilamentPresetRef *preset;
        int                      score;
        bool                     is_user;
    };
    std::vector<Match> matches;
    for (const auto &p : presets) {
        if (!p.is_visible || !p.is_compatible)
            continue;
        if (to_lower(p.type) != type_lower)
            continue;
        const std::string name_lower = to_lower(p.name);
        int               score      = 0;
        if (!brand_lower.empty() && name_lower.find(brand_lower) != std::string::npos)
            score += 20;
        if (!vendor_lower.empty() &&
            ((!p.vendor_name.empty() && to_lower(p.vendor_name) == vendor_lower) || name_lower.find(vendor_lower) != std::string::npos))
            score += 10;
        if (score == 0)
            continue;
        for (const auto &w : name_words(p.name))
            if (spool_words.count(w) == 0)
                score -= 5;
        matches.push_back({&p, score, !p.is_system});
    }
    if (matches.empty())
        return nullptr;
    std::sort(matches.begin(), matches.end(), [](const Match &a, const Match &b) {
        if (a.score != b.score)
            return a.score > b.score;
        if (a.is_user != b.is_user)
            return !a.is_user;
        return a.preset->name < b.preset->name;
    });
    return matches.front().preset;
}

inline std::string match_filament_preset(const std::vector<FilamentPresetRef> &presets,
                                         const std::string &                   vendor,
                                         const std::string &                   brand_name,
                                         const std::string &                   base_type)
{
    const FilamentPresetRef *match = match_filament_preset_ref(presets, vendor, brand_name, base_type);
    if (match == nullptr)
        return {};
    return match->filament_id.empty() ? match->name : match->filament_id;
}

inline std::string colour_hex(std::string raw)
{
    if (!raw.empty() && raw[0] == '#')
        raw = raw.substr(1);
    // 8-character HTML colours (#RRGGBBAA): keep RGB, drop alpha.
    if (raw.size() >= 8) {
        for (size_t i = 0; i < 8; ++i)
            if (!std::isxdigit(static_cast<unsigned char>(raw[i])))
                return {};
        raw = raw.substr(0, 6);
    } else if (raw.size() == 7 && raw[0] == '0') {
        // Creality reports "#0RRGGBB" (leading zero after '#') on some firmwares.
        raw = raw.substr(1);
    }
    if (raw.size() < 6)
        return {};
    for (size_t i = 0; i < 6; ++i)
        if (!std::isxdigit(static_cast<unsigned char>(raw[i])))
            return {};
    return "#" + raw.substr(0, 6);
}

inline bool iequals_ascii(const std::string &a, const std::string &b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (Slic3r::ascii_tolower(static_cast<unsigned char>(a[i])) != Slic3r::ascii_tolower(static_cast<unsigned char>(b[i])))
            return false;
    return true;
}

struct CfsSlot
{
    int         box_id   = 0; // raw printer boxId (0 is the external spool holder)
    int         slot_id  = 0; // 0..3 inside a CFS box
    std::string color_hex;
    std::string filament_type;
    std::string brand_name;
    std::string vendor;
    std::string variant; // "CFS", "CFS-C", ...
    bool        loaded   = false;
    bool        external = false;
};

struct CfsParseResult
{
    std::vector<CfsSlot> slots;
    int                  box_count = 0; // active CFS boxes (type 0)
    std::string          variant;       // first CFS box's variant, if named
    std::string          error;
    bool                 ok = false;
};

inline int json_int(const nlohmann::json &j, const char *key, int fallback, int lo, int hi)
{
    if (!j.is_object() || !j.contains(key))
        return fallback;
    const nlohmann::json &v = j[key];
    int                   n = fallback;
    try {
        if (v.is_number_integer())
            n = v.get<int>();
        else if (v.is_number()) {
            const double d = v.get<double>();
            if (!std::isfinite(d) || d < static_cast<double>(lo) || d > static_cast<double>(hi))
                return fallback;
            n = static_cast<int>(d);
        } else if (v.is_string())
            n = std::stoi(v.get<std::string>());
        else
            return fallback;
    } catch (...) {
        return fallback;
    }
    if (n < lo || n > hi)
        return fallback;
    return n;
}

inline std::string json_str(const nlohmann::json &j, const char *key)
{
    if (!j.is_object() || !j.contains(key) || !j[key].is_string())
        return {};
    return j[key].get<std::string>();
}

// Parse boxsInfo from the port-9999 WebSocket. Caps boxes/slots, never throws.
// Schema (K2 Combo F021): { boxsInfo: { materialBoxs: [ { id, state, type, model?,
//   materials: [ { id, state, vendor, type, name, color } ] } ] } }
// type 0 = CFS, type 1 = external spool holder. Empty CFS slots stay in the list.
inline CfsParseResult parse_cfs_response(const std::string &response, bool skip_external = false)
{
    CfsParseResult out;
    if (response.empty()) {
        out.error = "empty response";
        return out;
    }
    constexpr size_t kMaxMessage = 1024 * 1024;
    if (response.size() > kMaxMessage) {
        out.error = "message too large";
        return out;
    }
    nlohmann::json resp;
    try {
        resp = nlohmann::json::parse(response);
    } catch (...) {
        out.error = "JSON parse error";
        return out;
    }
    if (!resp.is_object()) {
        out.error = "invalid schema";
        return out;
    }
    nlohmann::json boxes = nlohmann::json::array();
    try {
        if (resp.contains("boxsInfo") && resp["boxsInfo"].is_object() && resp["boxsInfo"].contains("materialBoxs") &&
            resp["boxsInfo"]["materialBoxs"].is_array())
            boxes = resp["boxsInfo"]["materialBoxs"];
        else if (resp.contains("result") && resp["result"].is_object() && resp["result"].contains("boxsInfo") &&
                 resp["result"]["boxsInfo"].is_object() && resp["result"]["boxsInfo"].contains("materialBoxs") &&
                 resp["result"]["boxsInfo"]["materialBoxs"].is_array())
            boxes = resp["result"]["boxsInfo"]["materialBoxs"];
        else {
            out.error = "invalid schema (missing boxsInfo.materialBoxs)";
            return out;
        }
    } catch (...) {
        out.error = "invalid schema";
        return out;
    }

    constexpr int kMaxBoxes = 8;
    constexpr int kMaxSlots = 32;
    int           seen      = 0;
    for (const auto &box : boxes) {
        if (!box.is_object())
            continue;
        if (seen >= kMaxBoxes)
            break;
        ++seen;
        const int box_st   = json_int(box, "state", 0, 0, 16);
        const int box_type = json_int(box, "type", 0, 0, 16);
        const int box_id   = json_int(box, "id", 0, 0, 64);
        if (box_st != 1)
            continue;
        std::string variant = json_str(box, "model");
        if (variant.empty())
            variant = json_str(box, "cfsType");
        if (variant.empty())
            variant = json_str(box, "typeName");
        // K3 only (skip_external): other models keep the plain "CFS" name when none of the three is sent.
        if (variant.empty() && skip_external)
            variant = json_str(box, "materialBoxName");
        variant = cfs_variant_name(variant);

        if (box_type == 1) {
            if (skip_external)
                continue;
            CfsSlot s;
            s.box_id   = box_id;
            s.slot_id  = 0;
            s.external = true;
            s.variant  = "External";
            if (box.contains("materials") && box["materials"].is_array() && !box["materials"].empty() &&
                box["materials"][0].is_object()) {
                const auto &mat = box["materials"][0];
                s.vendor        = json_str(mat, "vendor");
                s.filament_type = json_str(mat, "type");
                s.brand_name    = json_str(mat, "name");
                s.color_hex     = colour_hex(json_str(mat, "color"));
                const int st    = json_int(mat, "state", 0, 0, 16);
                s.loaded        = st != 0 && !(s.vendor.empty() && s.filament_type.empty());
            }
            if (static_cast<int>(out.slots.size()) < kMaxSlots)
                out.slots.push_back(std::move(s));
            continue;
        }
        if (box_type != 0)
            continue;

        ++out.box_count;
        if (out.variant.empty())
            out.variant = variant;

        nlohmann::json mats = nlohmann::json::array();
        if (box.contains("materials") && box["materials"].is_array())
            mats = box["materials"];

        // Four physical slots, even when the firmware omitted an empty one.
        CfsSlot by_id[4];
        bool    have[4] = {};
        for (const auto &mat : mats) {
            if (!mat.is_object())
                continue;
            const int sid = json_int(mat, "id", -1, 0, 3);
            if (sid < 0 || have[sid])
                continue;
            have[sid]               = true;
            by_id[sid].box_id       = box_id;
            by_id[sid].slot_id      = sid;
            by_id[sid].vendor       = json_str(mat, "vendor");
            by_id[sid].filament_type = json_str(mat, "type");
            by_id[sid].brand_name   = json_str(mat, "name");
            by_id[sid].color_hex    = colour_hex(json_str(mat, "color"));
            by_id[sid].variant      = variant;
            const int st            = json_int(mat, "state", 0, 0, 16);
            // K2/K2 Pro: 0 empty, 1 loaded. K2 Plus: 1 selected, 2 loaded.
            by_id[sid].loaded = st != 0 && !(by_id[sid].vendor.empty() && by_id[sid].filament_type.empty());
        }
        for (int i = 0; i < 4; ++i) {
            if (static_cast<int>(out.slots.size()) >= kMaxSlots)
                break;
            if (!have[i]) {
                CfsSlot empty;
                empty.box_id  = box_id;
                empty.slot_id = i;
                empty.variant = variant;
                out.slots.push_back(std::move(empty));
            } else {
                out.slots.push_back(std::move(by_id[i]));
            }
        }
    }
    out.ok = true;
    return out;
}

// One K3 nozzle as the send dialog shows it. id is 1..4 on the wire.
struct K3Nozzle
{
    int         id          = 0;
    int         state       = 0;
    int         temperature = 0;
    int         target_temp = 0;
    int         box_id      = -1;
    int         slot_id     = -1;
    std::string filament_type;
    std::string color_hex;
    bool        loaded      = false;
};

struct K3NozzleParseResult
{
    std::vector<K3Nozzle> nozzles;
    std::string           error;
    bool                  ok = false;
};

inline const nlohmann::json *json_object_field(const nlohmann::json &resp, const char *key)
{
    if (!resp.is_object())
        return nullptr;
    if (resp.contains(key) && resp[key].is_object())
        return &resp[key];
    if (resp.contains("result") && resp["result"].is_object() && resp["result"].contains(key) && resp["result"][key].is_object())
        return &resp["result"][key];
    if (resp.contains("data") && resp["data"].is_object() && resp["data"].contains(key) && resp["data"][key].is_object())
        return &resp["data"][key];
    return nullptr;
}

// nozzleState from port 9999. Capture schema:
// { nozzleState: { selected, nozzles: [ { id, state, temperature, targetTemp,
//   filamentSource: { boxId, slotId } } ] } }
inline K3NozzleParseResult parse_k3_nozzle_state(const std::string &response)
{
    K3NozzleParseResult out;
    if (response.empty() || response.size() > 1024 * 1024) {
        out.error = "empty response";
        return out;
    }
    nlohmann::json resp;
    try {
        resp = nlohmann::json::parse(response);
    } catch (...) {
        out.error = "JSON parse error";
        return out;
    }
    const nlohmann::json *state = json_object_field(resp, "nozzleState");
    if (state == nullptr || !state->contains("nozzles") || !(*state)["nozzles"].is_array()) {
        out.error = "invalid schema (missing nozzleState.nozzles)";
        return out;
    }
    for (const auto &n : (*state)["nozzles"]) {
        if (!n.is_object() || out.nozzles.size() >= 8)
            continue;
        K3Nozzle z;
        z.id          = json_int(n, "id", 0, 0, 16);
        z.state       = json_int(n, "state", 0, 0, 16);
        z.temperature = json_int(n, "temperature", 0, -50, 500);
        z.target_temp = json_int(n, "targetTemp", 0, -50, 500);
        if (n.contains("filamentSource") && n["filamentSource"].is_object()) {
            z.box_id  = json_int(n["filamentSource"], "boxId", -1, -1, 64);
            z.slot_id = json_int(n["filamentSource"], "slotId", -1, -1, 16);
        }
        if (z.id > 0)
            out.nozzles.push_back(std::move(z));
    }
    out.ok = !out.nozzles.empty();
    if (!out.ok)
        out.error = "no nozzles";
    return out;
}

// One position of a K3's nozzleList: { nozzles: [ { id, diameter, flow } ] }, in the printer's order,
// which is tool order in CrealityPrint. diameter 0 = no nozzle fitted there (CrealityPrint's reading),
// -1 = the printer said something this cannot read.
struct K3NozzleSize
{
    int    id       = -1;
    double diameter = -1.0;
};

inline std::vector<K3NozzleSize> parse_k3_nozzle_sizes(const std::string &response)
{
    std::vector<K3NozzleSize> out;
    if (response.empty() || response.size() > 1024 * 1024)
        return out;
    const nlohmann::json resp = nlohmann::json::parse(response, nullptr, false);
    if (resp.is_discarded())
        return out;
    const nlohmann::json *list = json_object_field(resp, "nozzleList");
    if (list == nullptr || !list->contains("nozzles") || !(*list)["nozzles"].is_array())
        return out;
    for (const nlohmann::json &n : (*list)["nozzles"]) {
        if (out.size() >= 8)
            break;
        K3NozzleSize z;
        if (n.is_object()) {
            z.id = json_int(n, "id", -1, 0, 64);
            if (n.contains("diameter")) {
                const nlohmann::json &v = n["diameter"];
                double                d = -1.0;
                if (v.is_number())
                    d = v.get<double>();
                else if (v.is_string()) {
                    // Not std::stod: it follows the locale, and "0.6" must read the same everywhere.
                    const std::string text = v.get<std::string>();
                    size_t            read = 0;
                    d = string_to_double_decimal_point(text, &read);
                    if (read == 0)
                        d = -1.0;
                }
                // Anything outside a real nozzle's range is a unit or a field this does not know.
                if (std::isfinite(d) && (d == 0.0 || (d >= 0.05 && d <= 2.0)))
                    z.diameter = d;
            }
        }
        // Two positions with one id: the list cannot be joined to anything, so none of it is used.
        for (const K3NozzleSize &seen : out)
            if (z.id >= 0 && seen.id == z.id)
                return {};
        out.push_back(z);
    }
    return out;
}

// nozzleFilament: [ { id, sources: [ { boxId, slotId } ] } ], which box slots can feed which nozzle.
// Joined to the sizes as CrealityPrint does: (boxId, slotId) -> nozzle size. A slot that feeds nozzles
// of several sizes, or one whose size is unknown, is left out.
inline std::map<std::pair<int, int>, double> k3_slot_nozzle_sizes(const std::vector<K3NozzleSize> &sizes, const std::string &response)
{
    std::map<std::pair<int, int>, double> out;
    if (sizes.empty() || response.empty() || response.size() > 1024 * 1024)
        return out;
    const nlohmann::json resp = nlohmann::json::parse(response, nullptr, false);
    if (resp.is_discarded() || !resp.is_object())
        return out;
    const nlohmann::json *routes = nullptr;
    if (resp.contains("nozzleFilament"))
        routes = &resp["nozzleFilament"];
    else if (resp.contains("result") && resp["result"].is_object() && resp["result"].contains("nozzleFilament"))
        routes = &resp["result"]["nozzleFilament"];
    if (routes == nullptr || !routes->is_array())
        return out;
    for (const nlohmann::json &route : *routes) {
        const int id = json_int(route, "id", -1, 0, 64);
        if (id < 0 || !route.contains("sources") || !route["sources"].is_array())
            continue;
        double diameter = -1.0;
        for (const K3NozzleSize &z : sizes)
            if (z.id == id)
                diameter = z.diameter;
        for (const nlohmann::json &source : route["sources"]) {
            const int box  = json_int(source, "boxId", -1, 0, 64);
            const int slot = json_int(source, "slotId", -1, 0, 64);
            if (box < 0 || slot < 0)
                continue;
            const auto found = out.find({box, slot});
            if (found == out.end())
                out[{box, slot}] = diameter;
            else if (std::abs(found->second - diameter) > 0.01)
                found->second = -1.0;
        }
    }
    for (auto it = out.begin(); it != out.end();)
        it = it->second > 0.0 ? std::next(it) : out.erase(it);
    return out;
}

// Fill each nozzle's filament from the CFS / holder slot its filamentSource names.
inline void apply_k3_nozzle_filaments(K3NozzleParseResult &nozzles, const CfsParseResult &boxes)
{
    if (!nozzles.ok || !boxes.ok)
        return;
    for (K3Nozzle &z : nozzles.nozzles) {
        for (const CfsSlot &s : boxes.slots) {
            if (s.box_id == z.box_id && s.slot_id == z.slot_id) {
                z.filament_type = s.filament_type;
                z.color_hex     = s.color_hex;
                z.loaded        = s.loaded;
                break;
            }
        }
    }
}

// K3 with no CFS: four spool holders. Type 1 is the direct rack CrealityPrint
// hides as an "external" entry on F039; without a CFS those holders are the feed.
// Accepts one box of four materials or four boxes of one material. Never CFS.
// Not ok, so nothing is claimed about holders, unless the printer listed boxes, every one of them is
// such a rack (CrealityPrint's own test for "no CFS") and at least one is active.
inline CfsParseResult parse_k3_holder_response(const std::string &response)
{
    CfsParseResult out;
    const CfsParseResult cfs = parse_cfs_response(response, true);
    if (cfs.ok && cfs.box_count > 0) {
        out.error = "CFS present";
        return out;
    }
    if (response.empty() || response.size() > 1024 * 1024) {
        out.error = "empty response";
        return out;
    }
    nlohmann::json resp;
    try {
        resp = nlohmann::json::parse(response);
    } catch (...) {
        out.error = "JSON parse error";
        return out;
    }
    nlohmann::json boxes = nlohmann::json::array();
    try {
        if (resp.contains("boxsInfo") && resp["boxsInfo"].is_object() && resp["boxsInfo"].contains("materialBoxs") &&
            resp["boxsInfo"]["materialBoxs"].is_array())
            boxes = resp["boxsInfo"]["materialBoxs"];
        else if (resp.contains("result") && resp["result"].is_object() && resp["result"].contains("boxsInfo") &&
                 resp["result"]["boxsInfo"].is_object() && resp["result"]["boxsInfo"].contains("materialBoxs") &&
                 resp["result"]["boxsInfo"]["materialBoxs"].is_array())
            boxes = resp["result"]["boxsInfo"]["materialBoxs"];
        else {
            out.error = "invalid schema (missing boxsInfo.materialBoxs)";
            return out;
        }
    } catch (...) {
        out.error = "invalid schema";
        return out;
    }

    auto push_holder = [&](const nlohmann::json *mat, int box_id) {
        if (out.slots.size() >= 4)
            return;
        CfsSlot h;
        h.box_id   = box_id;
        h.slot_id  = static_cast<int>(out.slots.size());
        h.external = false;
        h.variant  = "K3";
        if (mat && mat->is_object()) {
            h.vendor        = json_str(*mat, "vendor");
            h.filament_type = json_str(*mat, "type");
            h.brand_name    = json_str(*mat, "name");
            h.color_hex     = colour_hex(json_str(*mat, "color"));
            const int st    = json_int(*mat, "state", 0, 0, 16);
            h.loaded        = st != 0 && !(h.vendor.empty() && h.filament_type.empty());
            const int sid   = json_int(*mat, "id", h.slot_id, 0, 3);
            h.slot_id       = sid;
        }
        out.slots.push_back(std::move(h));
    };

    int  seen       = 0;
    bool any_active = false;
    for (const auto &box : boxes) {
        if (!box.is_object() || seen >= 8)
            continue;
        ++seen;
        // A CFS that is listed but not active, or a smart rack (type 2): not a printer without a CFS.
        if (json_int(box, "type", 0, 0, 16) != 1) {
            out.slots.clear();
            out.error = "a box that is not a spool holder";
            return out;
        }
        const int box_id = json_int(box, "id", 0, 0, 64);
        // An inactive holder keeps its place, so the holders after it stay on their own nozzle.
        if (json_int(box, "state", 0, 0, 16) != 1) {
            push_holder(nullptr, box_id);
            continue;
        }
        any_active = true;
        if (box.contains("materials") && box["materials"].is_array() && !box["materials"].empty()) {
            for (const auto &mat : box["materials"]) {
                if (!mat.is_object())
                    continue;
                push_holder(&mat, box_id);
                if (out.slots.size() >= 4)
                    break;
            }
        } else {
            push_holder(nullptr, box_id);
        }
    }
    if (out.slots.empty() || !any_active) {
        out.slots.clear();
        out.error = "no spool holders reported";
        return out;
    }
    while (out.slots.size() < 4) {
        CfsSlot empty;
        empty.slot_id = static_cast<int>(out.slots.size());
        empty.variant = "K3";
        out.slots.push_back(std::move(empty));
    }
    out.ok = true;
    return out;
}

// G-code filament index, as Creality Print / upstream Orca:
// T{idx/4+1}{'A'+idx%4}. Destination box/slot travel in the mapped fields.
inline std::string color_match_id(int filament_index)
{
    if (filament_index < 0 || filament_index > 63)
        return {};
    return "T" + std::to_string(filament_index / 4 + 1) + std::string(1, static_cast<char>('A' + (filament_index % 4)));
}

// Tab-separated dialog / extendedInfo value. Tests and the send dialog share this
// so the id is never rebuilt beside the helper that produces it.
inline std::string color_match_value(int filament_index, const std::string &type, const std::string &color, int box_id, int material_id)
{
    const std::string id = color_match_id(filament_index);
    if (id.empty())
        return {};
    return id + "\t" + type + "\t" + color + "\t" + std::to_string(box_id) + "\t" + std::to_string(material_id);
}

// One used plate filament for colorMatch_n. Parallel to mapping_choice_positions().
struct ColorMatchFilament
{
    int         index { 0 };
    std::string type;
    std::string color;
};

// One PrintHostDevices::Slot as colorMatch sees it (cfs_box / cfs_material).
struct ColorMatchTarget
{
    int         box_id { -1 };
    int         material_id { -1 };
    std::string type;
    std::string color;
};

// Same colorMatch_* map the send dialog's extendedInfo() writes. `positions[i]` is
// mapping_choice_positions()[i] (index into slots, -1 = as sliced). Byte-identical to the
// old wxChoice GetSelection()-1 loop for the same choices.
inline std::map<std::string, std::string> color_match_from_positions(const std::vector<int> &             positions,
                                                                    const std::vector<ColorMatchFilament> &filaments,
                                                                    const std::vector<ColorMatchTarget> &  slots)
{
    std::map<std::string, std::string> out;
    int                                n = 0;
    for (size_t i = 0; i < positions.size() && i < filaments.size(); ++i) {
        const int slot = positions[i];
        if (slot < 0 || slot >= (int) slots.size())
            continue;
        const ColorMatchTarget &s = slots[slot];
        if (s.box_id < 0)
            continue;
        const std::string type  = filaments[i].type;
        const std::string color = filaments[i].color.empty() ? s.color : filaments[i].color;
        const std::string value = color_match_value(filaments[i].index, type, color, s.box_id, s.material_id);
        if (!value.empty())
            out["colorMatch_" + std::to_string(n++)] = value;
    }
    return out;
}

inline nlohmann::json op_gcode_file_cmd(const std::string &gcode_path, int enable_self_test)
{
    return nlohmann::json{{"method", "set"},
                          {"params", {{"opGcodeFile", "printprt:" + gcode_path}, {"enableSelfTest", enable_self_test}}}};
}

inline nlohmann::json color_match_cmd(const std::string &gcode_path, const nlohmann::json &list)
{
    return nlohmann::json{{"method", "set"}, {"params", {{"colorMatch", {{"path", gcode_path}, {"list", list}}}}}};
}

inline nlohmann::json multi_color_print_cmd(const std::string &gcode_path, int enable_self_test)
{
    return nlohmann::json{{"method", "set"},
                          {"params", {{"multiColorPrint", {{"gcode", gcode_path}, {"enableSelfTest", enable_self_test}}}}}};
}

// Tab-separated dialog value: id, type, colour, boxId, materialId.
inline nlohmann::json color_match_item_from_value(const std::string &val)
{
    std::vector<std::string> parts;
    std::string              part;
    for (char c : val) {
        if (c == '\t') {
            parts.push_back(part);
            part.clear();
        } else {
            part += c;
        }
    }
    parts.push_back(part);
    if (parts.size() < 5)
        return {};
    int box_id = 0, material_id = 0;
    try {
        box_id      = std::stoi(parts[3]);
        material_id = std::stoi(parts[4]);
    } catch (...) {
        return {};
    }
    if (box_id < 0 || box_id > 64 || material_id < 0 || material_id > 16)
        return {};
    return nlohmann::json{{"id", parts[0]}, {"type", parts[1]}, {"color", parts[2]}, {"boxId", box_id}, {"materialId", material_id}};
}

inline int enable_self_test_of(const std::map<std::string, std::string> &extended_info)
{
    const auto it = extended_info.find("enableSelfTest");
    if (it == extended_info.end() || it->second.empty())
        return 0;
    try {
        const int n = std::stoi(it->second);
        return n == 0 ? 0 : 1;
    } catch (...) {
        return 0;
    }
}

inline bool use_cfs_of(const std::map<std::string, std::string> &extended_info)
{
    const auto it = extended_info.find("useCFS");
    return it != extended_info.end() && it->second == "1";
}

// WebSocket start frames for gcode_path, from the send dialog's extended_info
// (useCFS, enableSelfTest, colorMatch_n). OrcaSlicer #16794: only a mapping onto
// CFS slots (boxId != 0) sends colorMatch + multiColorPrint. An empty mapping
// (failed / unanswered boxsInfo on a K1-family or other CFS-capable printer) or
// a mapping onto the spool holder is a plain opGcodeFile start. Never an empty
// colorMatch: firmware then flags materialStatus 1 for the whole job.
inline std::vector<std::string> start_print_commands(const std::string &                       gcode_path,
                                                     const std::map<std::string, std::string> &extended_info)
{
    const bool use_cfs          = use_cfs_of(extended_info);
    const int  enable_self_test = enable_self_test_of(extended_info);

    nlohmann::json color_list       = nlohmann::json::array();
    bool           use_spool_holder = false;
    if (use_cfs) {
        for (int i = 0;; ++i) {
            const auto it = extended_info.find("colorMatch_" + std::to_string(i));
            if (it == extended_info.end())
                break;
            nlohmann::json item = color_match_item_from_value(it->second);
            if (item.empty())
                continue;
            if (item.value("boxId", -1) == 0)
                use_spool_holder = true;
            color_list.push_back(std::move(item));
        }
    }

    std::vector<std::string> commands;
    if (use_cfs && !use_spool_holder && !color_list.empty()) {
        commands.push_back(color_match_cmd(gcode_path, color_list).dump());
        commands.push_back(multi_color_print_cmd(gcode_path, enable_self_test).dump());
    } else {
        commands.push_back(op_gcode_file_cmd(gcode_path, enable_self_test).dump());
    }
    return commands;
}

// Auto-match rank used by the send dialog (X3 + Creality Print ordering):
// CFS type+colour > CFS type > ext type+colour > ext type, then colour among leftovers.
// Lower rank wins; colour_dist breaks ties. Returns -1 when nothing is usable.
inline int auto_match_index(const std::string &type, const std::string &colour, const std::vector<CfsSlot> &slots)
{
    auto rgb_dist = [](const std::string &a, const std::string &b) -> double {
        if (a.size() < 7 || b.size() < 7)
            return 1e9;
        auto hex = [](char c) {
            c = static_cast<char>(Slic3r::ascii_tolower(static_cast<unsigned char>(c)));
            return c >= 'a' ? 10 + (c - 'a') : c - '0';
        };
        auto ch = [&](const std::string &s, int o) { return hex(s[o]) * 16 + hex(s[o + 1]); };
        const double dr = ch(a, 1) - ch(b, 1), dg = ch(a, 3) - ch(b, 3), db = ch(a, 5) - ch(b, 5);
        return dr * dr + dg * dg + db * db;
    };

    int    best   = -1;
    int    best_r = 99;
    double best_d = 1e12;
    for (size_t i = 0; i < slots.size(); ++i) {
        const CfsSlot &s = slots[i];
        if (!s.loaded)
            continue;
        const std::string plate_colour  = colour_hex(colour);
        const std::string slot_colour   = colour_hex(s.color_hex);
        const bool        type_ok       = !type.empty() && iequals_ascii(type, s.filament_type);
        const bool        colour_ok     = !plate_colour.empty() && !slot_colour.empty();
        const bool        type_conflict = !type.empty() && !s.filament_type.empty() && !iequals_ascii(type, s.filament_type);
        int               rank          = 99;
        if (type_ok && colour_ok && !s.external)
            rank = 0;
        else if (type_ok && !s.external)
            rank = 1;
        else if (type_ok && colour_ok && s.external)
            rank = 2;
        else if (type_ok && s.external)
            rank = 3;
        else if (colour_ok && !type_conflict)
            rank = 4;
        else
            continue;
        const double dist = colour_ok ? rgb_dist(plate_colour, slot_colour) : 1e9;
        if (best < 0 || rank < best_r || (rank == best_r && dist < best_d)) {
            best   = static_cast<int>(i);
            best_r = rank;
            best_d = dist;
        }
    }
    return best;
}

} // namespace CrealityPrintModel
} // namespace Slic3r

#endif
