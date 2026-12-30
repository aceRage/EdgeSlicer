#pragma once

// Edge: what the web page commands (web_list, web_read, web_click, web_set, web_scroll, web_wait; Tools/WebTools.cpp)
// may touch and may say. No wx and no web view here: which page may be read, the refs, the one fixed script that runs
// in a page, and the masking every string from a page goes through before it leaves the app.

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

// ---- which page -------------------------------------------------------------------------------

struct PageVerdict
{
    bool        allowed = false;
    std::string page;    // allowed: the page's path under resources/web, "home/index.html"; never a query
    std::string code;    // refused: foreign_page, login_page, canvas_page, empty_page
    std::string message; // refused: why, without the page's address
};
// `url` is the view's address at the time of the call; `own` is GUI_App::is_own_page_url(url): it comes from this
// process's page server (host and port) or is a file of the app's resources/web folder. An own page is allowed only
// when it is a page of resources/web, which leaves out the page server's other paths (/localfile/...), the login
// pages, and the bundled Flutter pages, whose content is drawn on a canvas.
PageVerdict page_verdict(const std::string& url, bool own);
// `url` without its query and fragment: what the script compares with the address of the page it runs in.
std::string page_address(const std::string& url);

// ---- refs -------------------------------------------------------------------------------------

// An element's ref, "p3.7.12": web view 3, document 7, element 12. A page that is loaded again is a new document, so
// an old ref never names another element.
struct WebRef
{
    std::uint64_t view = 0, document = 0, element = 0;
};
std::optional<WebRef>        parse_web_ref(const std::string& ref);
std::string                  format_web_ref(const WebRef& ref);
// A view's own ref, "p3".
std::optional<std::uint64_t> parse_view_ref(const std::string& ref);

// ---- the script ------------------------------------------------------------------------------

// The fixed script with `request` as its argument, written as an ASCII JSON literal: nothing a caller gives is ever
// part of the code. Its operations: read, click, set, scroll, state.
std::string page_script(const nlohmann::json& request);

// ---- what a page may say ----------------------------------------------------------------------

// `text` with what may be a secret replaced by "[masked]": `page_secret` (the page server's token) wherever it
// stands, everything after the host of an address, the token of a /r/<token>/ path, the value after "access code:",
// "token=" and their like, and runs that look like a key, a token or a serial number.
std::string mask_page_text(const std::string& text, const std::string& page_secret);
// The same for a text of one of the app's own panels, where "Pin: ..." speaks of a connector, not of a PIN.
std::string mask_panel_text(const std::string& text);
// Every string of `value`, at any depth, through mask_page_text().
nlohmann::json mask_page_json(nlohmann::json value, const std::string& page_secret);

// The elements of a read reply (masked already) as text, one per line, widget_list's way:
//   [p3.7.12] button "Vendors" #rail-vendors = value tip "..." (selected, disabled)
// `query`: only the elements whose line contains it, in any case. `omitted` counts those past `max_nodes`.
std::string format_page_nodes(const nlohmann::json& nodes, std::uint64_t view, std::uint64_t document, const std::string& query,
                              std::size_t max_nodes, std::size_t& shown, std::size_t& omitted);

}}} // namespace Slic3r::GUI::Mcp
