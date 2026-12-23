#ifndef slic3r_GUI_PluginSandboxDialog_hpp_
#define slic3r_GUI_PluginSandboxDialog_hpp_

#include <functional>
#include <string>

class wxWindow;

namespace Slic3r {
namespace GUI {

// "Run without the sandbox" for Python plugins (tests/design_plugins_unsandboxed_mode.md, UM-2): the
// questions and the actions behind Home > Plugins, the plugin inspector and Preferences. Compiled
// only with EDGE_PYTHON_PLUGINS.
//
// The mode is only ever turned on by the user's answer in the dialog shown here. Pages (Home, the
// inspector) can ask for the dialog; they cannot answer it, and neither they nor a plugin, a host call,
// background work, the phone hub or the command line can store the choice. All functions: UI thread.
namespace PluginSandboxUi {

// Once, after the plugin runtime started: badges, tab marks and the update notice follow the helpers'
// real sandbox state from then on.
void start();

// The one-time warning for this plugin's current files. When the user accepts, the choice is stored and
// the plugin's helper restarts at the next use; a plugin with Python packages first gets them in its own
// folder (in the background: preparing() is true meanwhile, and it stays sandboxed when that fails).
// Shown only on the UI thread of a visible main window (HomeTab::may_ask_about_sandbox). `done` runs on
// the UI thread, now or when the packages are in place, with "" or what went wrong.
void ask_run_without_sandbox(wxWindow* parent, const std::string& plugin_key, std::function<void(const std::string& error)> done);
bool preparing(const std::string& plugin_key);

// "Use the sandbox again": no question. The unsandboxed helper stops at once.
bool use_sandbox_again(const std::string& plugin_key, std::string& error);

// Preferences > "Allow plugins to run without the sandbox" being ticked. Names the plugins whose
// stored choice would count again. False: leave it off.
bool confirm_allow(wxWindow* parent);
// The preference was saved as `allowed`. Off: every unsandboxed helper stops at once.
void allow_changed(bool allowed);
// "Enable Python plugins" / "Allow plugins that are not signed" were changed. Off: the helpers that must
// not run any more stop at once.
void plugins_enabled_changed(bool enabled);
void allow_unsigned_changed(bool allowed);

// Stops helpers without the sandbox whose plugin's files changed, and shows one notice for each plugin
// that an update put back in the sandbox since the last call; its link opens the question again. Called when Home > Plugins is shown or installs a plugin, and by helper starts.
void announce_updated_plugins();

} // namespace PluginSandboxUi
} // namespace GUI
} // namespace Slic3r

#endif
