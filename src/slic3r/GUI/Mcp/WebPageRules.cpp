#include "WebPageRules.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_upper(char c) { return c >= 'A' && c <= 'Z'; }
bool is_lower(char c) { return c >= 'a' && c <= 'z'; }
bool is_alnum(char c) { return is_digit(c) || is_upper(c) || is_lower(c); }
bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
char to_lower(char c) { return is_upper(c) ? char(c - 'A' + 'a') : c; }

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), to_lower);
    return s;
}

bool contains(const std::string& text, const char* what) { return text.find(what) != std::string::npos; }

void replace_all(std::string& text, const std::string& what, const std::string& with)
{
    for (std::size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + with.size()))
        text.replace(at, what.size(), with);
}

const char* const kMasked = "[masked]";

// "http://user:pw@host:1984/r/abc?x=1" -> "http://host:1984/[masked]"
std::string mask_addresses(const std::string& text)
{
    std::string out;
    std::size_t done = 0;
    for (std::size_t at = text.find("://"); at != std::string::npos; at = text.find("://", at + 3)) {
        if (at < done)
            continue;
        std::size_t end = at + 3;
        while (end < text.size() && !is_space(text[end]) && text[end] != '"' && text[end] != '\'' && text[end] != '<' && text[end] != '>')
            ++end;
        std::size_t host_end = at + 3;
        while (host_end < end && text[host_end] != '/' && text[host_end] != '?' && text[host_end] != '#' && text[host_end] != '\\')
            ++host_end;
        std::string       host = text.substr(at + 3, host_end - at - 3);
        const std::size_t user = host.rfind('@');
        if (user != std::string::npos)
            host.erase(0, user + 1);
        out.append(text, done, at + 3 - done);
        out += host;
        if (end - host_end > 1)
            out += std::string("/") + kMasked;
        else
            out.append(text, host_end, end - host_end);
        done = end;
    }
    out.append(text, done, std::string::npos);
    return out;
}

// "/r/<token>/..." without a scheme: the hub's phone link and its camera paths.
std::string mask_link_paths(std::string text)
{
    for (std::size_t at = text.find("/r/"); at != std::string::npos; at = text.find("/r/", at + 3)) {
        std::size_t end = at + 3;
        while (end < text.size() && !is_space(text[end]) && text[end] != '/' && text[end] != '"')
            ++end;
        if (end > at + 3)
            text.replace(at + 3, end - at - 3, kMasked);
    }
    return text;
}

// "Access code: 12345678", "token=abc": the word, then ':' or '=', then a value.
std::string mask_named_values(std::string text, bool pins = true)
{
    static const std::array<const char*, 14> words{"access code", "access_code", "accesscode", "password", "passcode", "passphrase", "api key",
                                                   "api_key",     "apikey",      "token",      "secret",   "serial number", "serial", "pin"};
    std::string low = lower(text);
    for (const char* word : words) {
        const std::string w(word);
        if (!pins && w == "pin")
            continue;
        for (std::size_t at = low.find(w); at != std::string::npos; at = low.find(w, at + w.size())) {
            if (at > 0 && is_alnum(low[at - 1]))
                continue; // "spin: 3" is no PIN
            std::size_t i = at + w.size();
            while (i < low.size() && (low[i] == ' ' || low[i] == '"'))
                ++i;
            if (i >= low.size() || (low[i] != ':' && low[i] != '='))
                continue;
            ++i;
            while (i < low.size() && (is_space(low[i]) || low[i] == '"' || low[i] == '|'))
                ++i;
            std::size_t end = i;
            while (end < low.size() && !is_space(low[end]) && low[end] != '"' && low[end] != ',' && low[end] != '&')
                ++end;
            if (end == i || low.compare(i, std::string(kMasked).size(), kMasked) == 0)
                continue;
            text.replace(i, end - i, kMasked);
            low.replace(i, end - i, kMasked);
        }
    }
    return text;
}

bool looks_secret(const std::string& run)
{
    std::size_t digits = 0, upper = 0, low = 0, other = 0;
    bool        hex = true;
    for (char c : run) {
        digits += is_digit(c);
        upper += is_upper(c);
        low += is_lower(c);
        other += !is_alnum(c);
        hex = hex && (is_digit(c) || (to_lower(c) >= 'a' && to_lower(c) <= 'f'));
    }
    const std::size_t n = run.size();
    if (other == 0) {
        if (n >= 14 && low == 0 && digits >= 6 && upper >= 1) // a printer's serial number
            return true;
        if (n >= 16 && digits >= 3 && upper + low >= 3) // a key; words and dates have one or the other
            return true;
        return n >= 16 && hex && digits >= 1 && digits < n;
    }
    // base64url and the like
    return n >= 28 && other <= n / 10 && digits >= 3 && upper >= 3 && low >= 3;
}

std::string mask_key_runs(const std::string& text)
{
    auto part_of_run = [](char c) { return is_alnum(c) || c == '_' || c == '-'; };
    std::string out;
    for (std::size_t i = 0; i < text.size();) {
        if (!part_of_run(text[i])) {
            out += text[i++];
            continue;
        }
        std::size_t end = i;
        while (end < text.size() && part_of_run(text[end]))
            ++end;
        const std::string whole = text.substr(i, end - i);
        if (looks_secret(whole))
            out += kMasked;
        else {
            // the parts between separators: a file name keeps its words, a key inside it does not stay
            for (std::size_t a = 0; a < whole.size();) {
                std::size_t b = a;
                while (b < whole.size() && is_alnum(whole[b]))
                    ++b;
                const std::string piece = whole.substr(a, b - a);
                out += looks_secret(piece) ? std::string(kMasked) : piece;
                if (b < whole.size())
                    out += whole[b++];
                a = b;
            }
        }
        i = end;
    }
    return out;
}

std::string one_line(const std::string& text)
{
    std::string out;
    for (char c : text)
        out += c == '\n' || c == '\r' || c == '\t' ? ' ' : c;
    return out;
}

std::string text_member(const json& node, const char* key)
{
    const auto it = node.find(key);
    return it != node.end() && it->is_string() ? it->get<std::string>() : std::string();
}

bool parse_number(const std::string& text, std::size_t& at, std::uint64_t& out)
{
    const std::size_t from = at;
    out                    = 0;
    while (at < text.size() && is_digit(text[at]) && at - from < 15)
        out = out * 10 + std::uint64_t(text[at++] - '0');
    return at > from && out > 0;
}

} // namespace

std::string page_address(const std::string& url) { return url.substr(0, url.find_first_of("?#")); }

PageVerdict page_verdict(const std::string& url, bool own)
{
    PageVerdict       v;
    const std::string address = page_address(url);
    if (address.empty() || address == "about:blank") {
        v.code    = "empty_page";
        v.message = "The web view shows no page of the app: nothing is loaded yet, its address was refused in agent test mode, or a plug-in "
                    "drew it";
        return v;
    }
    auto foreign = [&v]() {
        v.code    = "foreign_page";
        v.message = "Not a page of the app itself (another site, a printer's own page or a page another process serves): the web page "
                    "commands read and click only the app's own pages";
        return v;
    };
    if (!own)
        return foreign();
    const std::string low = lower(address);
    // No spelling that a server or a file system could read as another path.
    if (contains(low, "..") || contains(low, "%2e") || contains(low, "%2f") || contains(low, "%5c") || contains(low, "\\"))
        return foreign();
    std::string path;
    if (low.compare(0, 7, "http://") == 0) {
        const std::size_t slash = low.find('/', 7);
        if (slash == std::string::npos || low.compare(slash, 5, "/web/") != 0)
            return foreign();
        path = address.substr(slash + 5);
    } else if (low.compare(0, 8, "file:///") == 0) {
        // `own` says the file lies in the app's resources/web; what follows that folder's last mention is the page.
        const std::size_t web = low.rfind("/resources/web/");
        const std::size_t any = web != std::string::npos ? web + 15 : low.rfind("/web/") + 5;
        if (web == std::string::npos && low.rfind("/web/") == std::string::npos)
            return foreign();
        path = address.substr(any);
    } else
        return foreign();
    const std::string low_path = lower(path);
    if (contains(low_path, "login")) {
        v.code    = "login_page";
        v.message = "A sign-in page is neither read nor clicked";
        return v;
    }
    if (low_path.compare(0, 12, "flutter_web/") == 0) {
        v.code    = "canvas_page";
        v.message = "This page is drawn on a canvas (Flutter), so it has no elements to list; window_screenshot shows it";
        return v;
    }
    v.allowed = true;
    v.page    = path;
    return v;
}

std::optional<WebRef> parse_web_ref(const std::string& ref)
{
    WebRef      r;
    std::size_t at = 1;
    if (ref.empty() || ref[0] != 'p' || !parse_number(ref, at, r.view) || at >= ref.size() || ref[at++] != '.' ||
        !parse_number(ref, at, r.document) || at >= ref.size() || ref[at++] != '.' || !parse_number(ref, at, r.element) || at != ref.size())
        return std::nullopt;
    return r;
}

std::string format_web_ref(const WebRef& ref)
{
    return "p" + std::to_string(ref.view) + "." + std::to_string(ref.document) + "." + std::to_string(ref.element);
}

std::optional<std::uint64_t> parse_view_ref(const std::string& ref)
{
    std::uint64_t view = 0;
    std::size_t   at   = 1;
    if (ref.empty() || ref[0] != 'p' || !parse_number(ref, at, view) || at != ref.size())
        return std::nullopt;
    return view;
}

std::string mask_page_text(const std::string& text, const std::string& page_secret)
{
    std::string out = text;
    if (page_secret.size() >= 8)
        replace_all(out, page_secret, kMasked);
    return mask_key_runs(mask_named_values(mask_link_paths(mask_addresses(out))));
}

std::string mask_panel_text(const std::string& text)
{
    return mask_key_runs(mask_named_values(mask_link_paths(mask_addresses(text)), false));
}

json mask_page_json(json value, const std::string& page_secret)
{
    if (value.is_string())
        return mask_page_text(value.get_ref<const std::string&>(), page_secret);
    if (value.is_array() || value.is_object())
        for (auto& child : value)
            child = mask_page_json(std::move(child), page_secret);
    return value;
}

std::string format_page_nodes(const json& nodes, std::uint64_t view, std::uint64_t document, const std::string& query, std::size_t max_nodes,
                              std::size_t& shown, std::size_t& omitted)
{
    shown = omitted = 0;
    std::string       out;
    const std::string wanted = lower(query);
    if (!nodes.is_array())
        return out;
    for (const json& node : nodes) {
        if (!node.is_object())
            continue;
        std::string line;
        if (const auto n = node.find("n"); n != node.end() && n->is_number_unsigned())
            line += "[" + format_web_ref({view, document, n->get<std::uint64_t>()}) + "] ";
        line += text_member(node, "role") + " \"" + one_line(text_member(node, "name")) + "\"";
        if (const std::string id = text_member(node, "id"); !id.empty())
            line += " #" + one_line(id);
        if (const auto v = node.find("value"); v != node.end() && v->is_string())
            line += " = \"" + one_line(v->get<std::string>()) + "\"";
        if (const std::string tip = text_member(node, "tip"); !tip.empty())
            line += " tip \"" + one_line(tip) + "\"";
        if (const std::string note = text_member(node, "note"); !note.empty())
            line += " " + one_line(note);
        if (const auto s = node.find("state"); s != node.end() && s->is_array() && !s->empty()) {
            line += " (";
            bool first = true;
            for (const json& word : *s)
                if (word.is_string()) {
                    line += (first ? "" : ", ") + word.get<std::string>();
                    first = false;
                }
            line += ")";
        }
        if (!wanted.empty() && lower(line).find(wanted) == std::string::npos)
            continue;
        if (shown >= max_nodes) {
            ++omitted;
            continue;
        }
        const auto depth = node.find("depth");
        if (wanted.empty() && depth != node.end() && depth->is_number_unsigned())
            out.append(2 * std::min<std::size_t>(depth->get<std::size_t>(), 20), ' ');
        out += line + "\n";
        ++shown;
    }
    return out;
}

}}} // namespace Slic3r::GUI::Mcp
