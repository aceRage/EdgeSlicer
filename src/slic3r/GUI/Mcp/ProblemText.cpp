#include "ProblemText.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

std::string hide_address_secrets(const std::string& text)
{
    std::string out;
    std::size_t at = 0;
    for (;;) {
        const std::size_t scheme = text.find("://", at);
        if (scheme == std::string::npos)
            break;
        const std::size_t host = scheme + 3;
        std::size_t       end  = text.find_first_of(" \t\r\n\"'<>", host);
        if (end == std::string::npos)
            end = text.size();
        std::size_t       path = std::min(text.find_first_of("/?#", host), end);
        const std::size_t user = text.rfind('@', path);
        out.append(text, at, host - at);
        const std::size_t from  = user != std::string::npos && user >= host && user < path ? user + 1 : host;
        const std::size_t query = std::min(text.find_first_of("?#", path), end);
        out.append(text, from, query - from);
        if (query < end)
            out += "...";
        at = end;
    }
    return out.append(text, at, std::string::npos);
}

std::string reply_text(const std::string& text, std::size_t limit, bool* cut)
{
    // Every byte that is no UTF-8 replaced, so the reply can be written as JSON.
    std::string out = json::parse(json(hide_address_secrets(text)).dump(-1, ' ', false, json::error_handler_t::replace)).get<std::string>();
    const bool  too_long = out.size() > limit;
    if (too_long) {
        std::size_t end = limit;
        while (end > 0 && (static_cast<unsigned char>(out[end]) & 0xC0) == 0x80)
            --end;
        out.resize(end);
    }
    if (cut != nullptr)
        *cut = too_long;
    return out;
}

json tip_json(const std::string& text, std::size_t page, std::size_t pages, bool collapsed)
{
    if (collapsed)
        return {{"collapsed", true}};
    // The marks are control characters (imconfig.h).
    std::string plain;
    std::copy_if(text.begin(), text.end(), std::back_inserter(plain),
                 [](char c) { return static_cast<unsigned char>(c) >= 0x20 || c == '\n' || c == '\t'; });
    bool cut = false;
    json out{{"text", reply_text(plain, kMaxProblemText, &cut)}, {"page", page}, {"pages", pages}};
    if (cut)
        out["cut"] = true;
    return out;
}

SettingName setting_name(const std::string& link_key)
{
    const std::size_t at = link_key.rfind("@T");
    if (at == std::string::npos || at == 0 || at + 2 >= link_key.size() || link_key.size() - at > 5)
        return {link_key, 0};
    int nozzle = 0;
    for (std::size_t i = at + 2; i < link_key.size(); ++i) {
        if (link_key[i] < '0' || link_key[i] > '9')
            return {link_key, 0};
        nozzle = nozzle * 10 + (link_key[i] - '0');
    }
    return nozzle > 0 ? SettingName{link_key.substr(0, at), nozzle} : SettingName{link_key, 0};
}

json target_json(const Ops::ProblemTarget& target, const ObjectLookup& lookup)
{
    json        out     = json::object();
    json        objects = json::array();
    std::size_t left    = 0;
    for (const std::size_t id : target.objects) {
        const std::optional<NamedObject> found = lookup ? lookup(id, target.instance) : std::nullopt;
        if (!found)
            continue;
        if (std::any_of(objects.begin(), objects.end(), [&found](const json& o) { return o["index"] == found->index; }))
            continue;
        if (objects.size() >= kMaxProblemTarget) {
            ++left;
            continue;
        }
        json one{{"index", found->index}, {"name", reply_text(found->name)}};
        if (found->instance >= 0)
            one["instance"] = found->instance;
        objects.push_back(std::move(one));
    }
    if (!objects.empty())
        out["objects"] = std::move(objects);
    if (left > 0)
        out["objects_left_out"] = left;
    if (!target.setting.empty()) {
        const SettingName setting = setting_name(target.setting);
        out["setting"]            = setting.key;
        if (setting.nozzle > 0)
            out["nozzle"] = setting.nozzle;
    }
    return out;
}

json problems_json(const std::vector<ListedProblem>& problems, const ObjectLookup& lookup)
{
    json                              listed   = json::array();
    json                              warnings = json::array();
    std::vector<const ListedProblem*> seen;
    std::size_t                       left = 0;
    for (const ListedProblem& one : problems) {
        const Ops::PlateProblem& p = one.problem;
        if (p.text.empty() || std::any_of(seen.begin(), seen.end(), [&](const ListedProblem* s) {
                return s->source == one.source && s->problem.text == p.text && s->problem.target == p.target;
            }))
            continue;
        seen.push_back(&one);
        if (listed.size() >= kMaxProblems) {
            ++left;
            continue;
        }
        bool              cut  = false;
        const std::string text = reply_text(p.text, kMaxProblemText, &cut);
        json              entry{{"level", p.error ? "error" : "warning"}, {"source", one.source}, {"text", text}};
        if (cut)
            entry["cut"] = true;
        if (!one.step.empty())
            entry["step"] = one.step;
        entry.update(target_json(p.target, lookup));
        listed.push_back(std::move(entry));
        if (std::find(warnings.begin(), warnings.end(), json(text)) == warnings.end())
            warnings.push_back(text);
    }
    json out{{"problems", std::move(listed)}, {"warnings", std::move(warnings)}};
    if (left > 0)
        out["problems_left_out"] = left;
    return out;
}

json skip_reason_json(const json& plate)
{
    if (plate.is_null())
        return {{"reason_code", "gone"}, {"reason", "The plate is no longer in the project"}};
    if (const auto problems = plate.find("problems"); problems != plate.end())
        for (const json& one : *problems)
            if (one.value("level", std::string()) == "error" && one.value("source", std::string()) == "check")
                return {{"reason_code", "check_failed"}, {"reason", one.value("text", std::string())}};
    return {{"reason_code", "not_reached"}, {"reason", "The slice ended before this plate; the check notes no error of its own"}};
}

std::optional<NotificationRef> parse_notification_ref(const std::string& ref)
{
    const std::size_t dot = ref.find('.');
    if (dot == std::string::npos || dot < 2 || dot > 19 || ref[0] != 'n' || dot + 1 == ref.size())
        return std::nullopt;
    NotificationRef out;
    for (std::size_t i = 1; i < dot; ++i) {
        if (ref[i] < '0' || ref[i] > '9')
            return std::nullopt;
        out.serial = out.serial * 10 + std::uint64_t(ref[i] - '0');
    }
    out.button = ref.substr(dot + 1);
    return out;
}

}}} // namespace Slic3r::GUI::Mcp
