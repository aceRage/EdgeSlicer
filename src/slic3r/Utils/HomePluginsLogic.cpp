#include "HomePluginsLogic.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include "HomeTabLogic.hpp"

#include <algorithm>
#include <cctype>

namespace Slic3r { namespace HomeTab {

using json = nlohmann::json;

static const char* const k_path_keys[] = {"entry_path", "plugin_root", "path", "thumbnail_url", "sharing_token"};

static bool has_path_separator(const std::string& s) { return s.find('/') != std::string::npos || s.find('\\') != std::string::npos; }

json sanitize_plugin_card(json card)
{
    if (!card.is_object())
        return json::object();
    for (const char* key : k_path_keys)
        card.erase(key);
    return card;
}

void apply_sandbox_view(PluginView& view, const PluginSandboxView& sandbox)
{
    using Seen = PluginSandboxView::Seen;
    // A helper started without the sandbox is shown as such unless EdgeSlicer saw it confined.
    view.no_sandbox = sandbox.running && sandbox.by_choice && sandbox.seen != Seen::Confined;
    view.sandbox_unavailable = sandbox.running && !sandbox.by_choice &&
                               (sandbox.seen == Seen::Unconfined || (sandbox.seen == Seen::Unknown && !sandbox.report_applied));
    view.sandbox_choice = !sandbox.switch_offered ? "" : sandbox.choice_counts ? "chosen" : sandbox.preparing ? "preparing" : "offer";
}

std::string plugin_title(const std::string& title, bool no_sandbox, const std::string& mark)
{
    // One space for any run of white space, so that "No  sandbox" is found too.
    std::string own;
    for (const char c : title) {
        const bool space = c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
        if (!space)
            own += c;
        else if (!own.empty() && own.back() != ' ')
            own += ' ';
    }
    const auto lower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(Slic3r::ascii_tolower(c)); });
        return s;
    };
    for (const std::string& word : {lower(mark), std::string("no sandbox"), std::string("no-sandbox")}) {
        if (word.empty())
            continue;
        for (std::size_t at; (at = lower(own).find(word)) != std::string::npos;)
            own.erase(at, word.size());
    }
    const char* const edge = " -:|";
    const std::size_t from = own.find_first_not_of(edge);
    own                    = from == std::string::npos ? std::string() : own.substr(from, own.find_last_not_of(" ") - from + 1);
    if (!no_sandbox)
        return own;
    return own.empty() ? mark : mark + " - " + own;
}

int plugins_without_sandbox(const std::vector<PluginView>& items)
{
    return static_cast<int>(std::count_if(items.begin(), items.end(), [](const PluginView& v) {
        return !v.plugin_key.empty() && (v.no_sandbox || v.sandbox_unavailable || v.sandbox_choice == "chosen");
    }));
}

bool may_ask_about_sandbox(const SandboxQuestionContext& ctx)
{
    return ctx.ui_thread && ctx.window_shown && !ctx.hub_managed && !ctx.closing;
}

json plugin_card(const PluginView& view)
{
    json card;
    card["plugin_key"]          = view.plugin_key;
    card["name"]                = view.name.empty() ? view.plugin_key : view.name;
    card["version"]             = view.version;
    card["author"]              = view.author;
    card["description"]         = view.description.size() > 600 ? view.description.substr(0, 600) : view.description;
    card["source"]              = view.source == "catalog" ? "catalog" : "local";
    card["loaded"]              = view.loaded;
    card["enabled"]             = view.enabled;
    card["loading"]             = view.loading;
    card["error"]               = view.error;
    card["update_available"]    = view.update_available;
    card["trust"]               = view.trust; // Phase 5: host fills Signed / Approved locally / Untrusted
    card["in_process_pipeline"] = view.in_process_pipeline;
    card["running_unsandboxed"] = view.running_unsandboxed;
    card["no_sandbox"]          = view.no_sandbox;
    card["sandbox_unavailable"] = view.sandbox_unavailable;
    card["sandbox_choice"]      = (view.sandbox_choice == "offer" || view.sandbox_choice == "chosen" || view.sandbox_choice == "preparing") ?
                                       view.sandbox_choice : "";
    card["lan_access"]          = (view.lan_access == "allowed" || view.lan_access == "denied") ? view.lan_access : "";
    card["localhost_access"] = (view.localhost_access == "allowed" || view.localhost_access == "denied") ? view.localhost_access : "";
    card["import_access"]    = (view.import_access == "allowed" || view.import_access == "denied") ? view.import_access : "";
    card["link_access"]      = (view.link_access == "allowed" || view.link_access == "denied") ? view.link_access : "";
    card["preset_access"]    = (view.preset_access == "allowed" || view.preset_access == "denied") ? view.preset_access : "";
    card["storage_bytes"]    = view.storage_bytes >= 0 ? json(view.storage_bytes) : json();
    card["imports_bytes"]    = view.imports_bytes >= 0 ? json(view.imports_bytes) : json();
    card["can_run"]             = false;
    card["run_state"]   = (view.run_state == "running" || view.run_state == "success" || view.run_state == "failure") ? view.run_state : "";
    card["run_message"] = sanitize_run_message(view.run_message);

    std::vector<std::string> types = view.types;
    types.erase(std::remove(types.begin(), types.end(), std::string()), types.end());
    json caps = json::array();
    for (const PluginCapabilityView& c : view.capabilities) {
        if (c.name.empty() && c.type.empty())
            continue;
        caps.push_back({{"name", c.name}, {"type", c.type}, {"enabled", c.enabled}});
        if (c.type == "script")
            card["can_run"] = true;
        if (!c.type.empty() && std::find(types.begin(), types.end(), c.type) == types.end())
            types.push_back(c.type);
    }
    if (!card["can_run"].get<bool>() && std::find(types.begin(), types.end(), std::string("script")) != types.end())
        card["can_run"] = true;
    card["types"]        = types;
    card["capabilities"] = std::move(caps);
    return sanitize_plugin_card(std::move(card));
}

json plugins_message(const std::vector<PluginView>& items, bool loading, const std::string& error, bool host_fallback)
{
    json list = json::array();
    for (const PluginView& item : items)
        if (!item.plugin_key.empty())
            list.push_back(plugin_card(item));
    return {{"type", "plugins"},
            {"items", std::move(list)},
            {"loading", loading},
            {"error", error},
            {"catalog", false}, // Phase 11 placeholder
            {"host_fallback", host_fallback},
            {"no_sandbox_count", plugins_without_sandbox(items)}};
}

bool is_listed_plugin_key(const std::string& key, const std::vector<std::string>& listed)
{
    if (key.empty() || has_path_separator(key))
        return false;
    return is_listed(key, listed);
}

bool is_listed_capability(const std::string& name, const std::string& type, const std::vector<PluginCapabilityView>& listed)
{
    if (name.empty())
        return false;
    for (const PluginCapabilityView& cap : listed) {
        if (cap.name == name && cap.type == type)
            return true;
    }
    return false;
}

std::string sanitize_run_message(std::string text)
{
    auto basename_of = [](const std::string& path) {
        const auto slash = path.find_last_of("/\\");
        return slash == std::string::npos ? path : path.substr(slash + 1);
    };
    auto is_absolute = [](const std::string& path) {
        if (path.empty())
            return false;
        if (path.front() == '/' || path.front() == '\\')
            return true;
        return path.size() >= 3 && Slic3r::is_ascii_alpha(static_cast<unsigned char>(path.front())) != 0 && path[1] == ':' &&
               (path[2] == '\\' || path[2] == '/');
    };

    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        const auto pos = text.find("File \"", i);
        if (pos == std::string::npos) {
            out.append(text, i, std::string::npos);
            break;
        }
        out.append(text, i, pos - i);
        out += "File \"";
        const auto start = pos + 6;
        const auto end   = text.find('"', start);
        if (end == std::string::npos) {
            out.append(text, start, std::string::npos);
            break;
        }
        const std::string path = text.substr(start, end - start);
        out += is_absolute(path) ? basename_of(path) : path;
        out += '"';
        i = end + 1;
    }
    if (out.size() > 400)
        out.resize(400);
    return out;
}

bool plugin_card_leaks_path(const json& card)
{
    if (!card.is_object())
        return false;
    for (const char* key : k_path_keys)
        if (card.contains(key))
            return true;
    return false;
}

}} // namespace Slic3r::HomeTab
