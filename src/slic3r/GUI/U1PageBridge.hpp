#pragma once

// The U1 page's (resources/web/orca/u1.html) channel to U1Page: "u1_call:{...}" over the "wx" script channel in,
// window.__u1Answer({ n, ok, result | error }) out. Each call runs on a thread of its own; a printer that does not
// answer holds nothing else up.

#include <functional>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace GUI {
namespace U1PageBridge {

// What the page needs of the view it is in. GUI thread, and only while the view lives.
struct View
{
    std::function<void(const nlohmann::json& answer)> reply;        // dropped by the view once it shows another printer
    std::function<bool()>                             is_shown;     // the page is on screen
    std::function<bool()>                             has_storage;  // its Storage tab is this printer's
    std::function<void()>                             show_storage;
    std::function<nlohmann::json()>                   start;        // U1DeviceTab::start_page() for this page
    std::function<void(const std::string& what)>      account;      // a button of that page: "login", "add", "again", "theirs"
    std::function<void()>                             answered;     // the account may be another one than before the question
};

// GUI thread. `id`: the printer the page's address names, the only one it may ask about. False for a message that is
// none, or that names another printer.
bool handle(const std::string& message, const std::string& id, std::weak_ptr<bool> alive, View view);

// The Device tab shows this printer now: another one's way through the account, chosen by a person, is over.
void picked(const std::string& id);

// The view goes away, or the app ends: no camera of a printer is left running. At most a few seconds.
void stop();

} // namespace U1PageBridge
} // namespace GUI
} // namespace Slic3r
